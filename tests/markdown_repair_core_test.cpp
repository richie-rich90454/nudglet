// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/markdown_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <variant>

TEST_CASE("Markdown Repair leaves a leading horizontal rule and prose alone") {
    const std::string markdown = "---\nordinary prose   \n- ordinary list   \n";

    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "---\nordinary prose  \n- ordinary list  \n");
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::invalid_front_matter;
    }));
}

TEST_CASE("Markdown Repair closes probable unclosed key-value front matter") {
    const std::string markdown = "---\ntitle: Example\nsummary: bounded repair\n";

    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown + "---\n");
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::invalid_front_matter &&
               finding.repaired;
    }));
}

TEST_CASE("Markdown Repair handles backslash pairs without false escape findings") {
    const std::string markdown = R"(paired \\q; suspicious \q; three \\\q.)";

    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::escaping;
    }) == 2);
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::escaping && finding.repaired;
    }));
}

