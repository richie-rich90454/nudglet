// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/git_patch_inspector.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <stop_token>
#include <string>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::GitPatchFinding;
using nudglet::diagnostics::GitPatchFindingKind;
using nudglet::diagnostics::GitPatchInspectorOptions;
using nudglet::diagnostics::GitPatchInspectorReport;
using nudglet::diagnostics::GitPatchSourceFiles;
using nudglet::diagnostics::inspect_git_patch;

GitPatchInspectorReport report_of(const OperationResult<GitPatchInspectorReport>& result) {
    REQUIRE(std::holds_alternative<GitPatchInspectorReport>(result));
    return std::get<GitPatchInspectorReport>(result);
}

OperationError error_of(const OperationResult<GitPatchInspectorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_finding(const GitPatchInspectorReport& report, GitPatchFindingKind kind) {
    return std::any_of(report.findings.begin(), report.findings.end(),
                       [kind](const GitPatchFinding& finding) { return finding.kind == kind; });
}

TEST_CASE("Git Patch Inspector dry-runs a valid modification against supplied source") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "index 1111111..2222222 100644\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1,3 +1,3 @@\n"
                              " before\n"
                              "-old value\n"
                              "+new value\n"
                              " after\n";
    const GitPatchSourceFiles source{{"file.txt", "before\nold value\nafter\n"}};

    const auto report = report_of(inspect_git_patch(patch, source));
    REQUIRE(report.files.size() == 1U);
    CHECK(report.files[0].preview_available);
    CHECK(report.files[0].preview_text == "before\nnew value\nafter\n");
    CHECK(report.error_count == 0U);
    CHECK(report.preview_bytes == report.files[0].preview_text.size());
}

TEST_CASE("Git Patch Inspector previews additions and deletions") {
    const std::string addition = "diff --git a/new.txt b/new.txt\n"
                                 "new file mode 100644\n"
                                 "--- /dev/null\n"
                                 "+++ b/new.txt\n"
                                 "@@ -0,0 +1,2 @@\n"
                                 "+first\n"
                                 "+second\n";
    const auto added = report_of(inspect_git_patch(addition, {}));
    REQUIRE(added.files.size() == 1U);
    CHECK(added.files[0].added);
    CHECK(added.files[0].preview_available);
    CHECK(added.files[0].preview_text == "first\nsecond\n");

    const std::string deletion = "diff --git a/old.txt b/old.txt\n"
                                 "deleted file mode 100644\n"
                                 "--- a/old.txt\n"
                                 "+++ /dev/null\n"
                                 "@@ -1,2 +0,0 @@\n"
                                 "-first\n"
                                 "-second\n";
    const auto deleted = report_of(inspect_git_patch(deletion, {{"old.txt", "first\nsecond\n"}}));
    REQUIRE(deleted.files.size() == 1U);
    CHECK(deleted.files[0].deleted);
    CHECK(deleted.files[0].preview_available);
    CHECK(deleted.files[0].preview_text.empty());
}

TEST_CASE("Git Patch Inspector rejects incorrect hunk line counts") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1,3 +1,2 @@\n"
                              " old\n"
                              "-next\n"
                              "+new\n";
    const auto report = report_of(inspect_git_patch(patch, {{"file.txt", "old\nnext\n"}}));
    CHECK(has_finding(report, GitPatchFindingKind::invalid_structure));
    REQUIRE(report.files.size() == 1U);
    CHECK_FALSE(report.files[0].preview_available);
}

TEST_CASE("Git Patch Inspector reports missing context and missing source separately") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1 +1 @@\n"
                              "-expected\n"
                              "+replacement\n";
    const auto mismatch = report_of(inspect_git_patch(patch, {{"file.txt", "actual\n"}}));
    CHECK(has_finding(mismatch, GitPatchFindingKind::missing_context));
    REQUIRE(mismatch.files.size() == 1U);
    CHECK_FALSE(mismatch.files[0].preview_available);

    const auto missing = report_of(inspect_git_patch(patch, {}));
    CHECK(has_finding(missing, GitPatchFindingKind::missing_context));
}

TEST_CASE("Git Patch Inspector reports added-line whitespace corruption") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1 +1 @@\n"
                              "-old\n"
                              "+new value \t\n";
    const auto report = report_of(inspect_git_patch(patch, {{"file.txt", "old\n"}}));
    CHECK(has_finding(report, GitPatchFindingKind::whitespace_error));
    CHECK(report.warning_count == 1U);
    REQUIRE(report.files.size() == 1U);
    CHECK(report.files[0].preview_available);
}

TEST_CASE("Git Patch Inspector identifies unresolved merge conflict markers") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1 +1,4 @@\n"
                              " stable\n"
                              "+<<<<<<< feature\n"
                              "+=======\n"
                              "+>>>>>>> main\n";
    const auto report = report_of(inspect_git_patch(patch, {{"file.txt", "stable\n"}}));
    CHECK(has_finding(report, GitPatchFindingKind::conflict_marker));
    CHECK(report.error_count >= 3U);
}

TEST_CASE("Git Patch Inspector checks conflict markers only in the resulting file") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1,3 +1 @@\n"
                              "-<<<<<<< feature\n"
                              "-=======\n"
                              "->>>>>>> main\n"
                              "+resolved\n";
    const auto report =
        report_of(inspect_git_patch(patch, {{"file.txt", "<<<<<<< feature\n=======\n>>>>>>> main\n"}}));
    CHECK_FALSE(has_finding(report, GitPatchFindingKind::conflict_marker));
    REQUIRE(report.files.size() == 1U);
    CHECK(report.files.front().preview_available);
    CHECK(report.files.front().preview_text == "resolved\n");
}

TEST_CASE("Git Patch Inspector preserves CRLF endings in added patch lines") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "new file mode 100644\n"
                              "--- /dev/null\n"
                              "+++ b/file.txt\n"
                              "@@ -0,0 +1 @@\n"
                              "+new value\r\n";
    const auto report = report_of(inspect_git_patch(patch, {}));
    REQUIRE(report.files.size() == 1U);
    CHECK(report.files.front().preview_available);
    CHECK(report.files.front().preview_text == "new value\r\n");
}

TEST_CASE("Git Patch Inspector rejects duplicate deletion sections") {
    const std::string section = "diff --git a/file.txt b/file.txt\n"
                                "deleted file mode 100644\n"
                                "--- a/file.txt\n"
                                "+++ /dev/null\n"
                                "@@ -1 +0,0 @@\n"
                                "-old value\n";
    const auto report = report_of(inspect_git_patch(section + section, {{"file.txt", "old value\n"}}));
    CHECK(has_finding(report, GitPatchFindingKind::path_inconsistency));
}

TEST_CASE("Git Patch Inspector rejects an empty Git file section") {
    const auto report =
        report_of(inspect_git_patch("diff --git a/file.txt b/file.txt\n", {{"file.txt", "unchanged\n"}}));
    CHECK(has_finding(report, GitPatchFindingKind::invalid_structure));
}

TEST_CASE("Git Patch Inspector reports binary changes and honors expected paths") {
    const std::string patch = "diff --git a/image.png b/image.png\n"
                              "index 1111111..2222222 100644\n"
                              "Binary files a/image.png and b/image.png differ\n";
    const auto unexpected = report_of(inspect_git_patch(patch, {}));
    REQUIRE(unexpected.files.size() == 1U);
    CHECK(unexpected.files[0].binary);
    CHECK_FALSE(unexpected.files[0].preview_available);
    CHECK(has_finding(unexpected, GitPatchFindingKind::unexpected_binary_change));

    GitPatchInspectorOptions options;
    options.expected_binary_paths.insert("image.png");
    const auto expected = report_of(inspect_git_patch(patch, {}, options));
    CHECK_FALSE(has_finding(expected, GitPatchFindingKind::unexpected_binary_change));
    CHECK(expected.files[0].binary);

    const std::string git_binary = "diff --git a/blob.dat b/blob.dat\n"
                                   "index 1111111..2222222 100644\n"
                                   "GIT binary patch\n"
                                   "literal 1\n"
                                   "opaque payload\n";
    const auto opaque = report_of(inspect_git_patch(git_binary, {}));
    CHECK(opaque.files[0].binary);
    CHECK_FALSE(has_finding(opaque, GitPatchFindingKind::invalid_structure));
}

TEST_CASE("Git Patch Inspector validates path safety and header consistency") {
    const std::string unsafe = "diff --git a/../outside.txt b/../outside.txt\n"
                               "--- a/../outside.txt\n"
                               "+++ b/../outside.txt\n"
                               "@@ -1 +1 @@\n"
                               "-old\n"
                               "+new\n";
    const auto unsafe_report = report_of(inspect_git_patch(unsafe, {{"file.txt", "old\n"}}));
    CHECK(has_finding(unsafe_report, GitPatchFindingKind::unsafe_path));

    const std::string inconsistent = "diff --git a/one.txt b/one.txt\n"
                                     "--- a/one.txt\n"
                                     "+++ b/two.txt\n"
                                     "@@ -1 +1 @@\n"
                                     "-old\n"
                                     "+new\n";
    const auto inconsistent_report = report_of(inspect_git_patch(inconsistent, {{"one.txt", "old\n"}}));
    CHECK(has_finding(inconsistent_report, GitPatchFindingKind::path_inconsistency));

    const std::string invalid_octal = "diff --git \"a/\\777\" \"b/\\777\"\n"
                                      "--- \"a/\\777\"\n"
                                      "+++ \"b/\\777\"\n"
                                      "@@ -1 +1 @@\n"
                                      "-old\n"
                                      "+new\n";
    const auto invalid_octal_report = report_of(inspect_git_patch(invalid_octal, {}));
    CHECK(has_finding(invalid_octal_report, GitPatchFindingKind::invalid_structure));
}

TEST_CASE("Git Patch Inspector enforces input, preview, and finding limits") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1 +1 @@\n"
                              "-old\n"
                              "+new text\n";
    GitPatchInspectorOptions options;
    options.maximum_preview_bytes = 2U;
    options.maximum_findings = 1U;
    const auto report = report_of(inspect_git_patch(patch, {{"file.txt", "old\n"}}, options));
    CHECK(report.previews_truncated);
    CHECK(report.findings_truncated == false);
    REQUIRE(report.files.size() == 1U);
    CHECK_FALSE(report.files[0].preview_available);

    const std::string oversized(nudglet::diagnostics::kGitPatchInspectorMaximumPatchBytes + 1U, ' ');
    CHECK(error_of(inspect_git_patch(oversized, {})).code == OperationErrorCode::invalid_input);

    const std::string conflict_patch = "diff --git a/file.txt b/file.txt\n"
                                       "new file mode 100644\n"
                                       "--- /dev/null\n"
                                       "+++ b/file.txt\n"
                                       "@@ -0,0 +1,2 @@\n"
                                       "+<<<<<<< first\n"
                                       "+>>>>>>> second\n";
    options.maximum_preview_bytes = nudglet::diagnostics::kGitPatchInspectorMaximumPreviewBytes;
    const auto capped = report_of(inspect_git_patch(conflict_patch, {}, options));
    CHECK(capped.error_count == 2U);
    CHECK(capped.findings.size() == 1U);
    CHECK(capped.findings_truncated);
}

TEST_CASE("Git Patch Inspector stops when cancellation is already requested") {
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto result = inspect_git_patch("", {}, {}, cancellation.get_token());
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
}

TEST_CASE("Git Patch Inspector preserves source line endings and no-final-newline additions") {
    const std::string patch = "diff --git a/file.txt b/file.txt\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1 +1 @@\n"
                              "-old\r\n"
                              "+new\n"
                              "\\ No newline at end of file\n";
    const auto report = report_of(inspect_git_patch(patch, {{"file.txt", "old\r\n"}}));
    REQUIRE(report.files.size() == 1U);
    CHECK(report.files[0].preview_available);
    CHECK(report.files[0].preview_text == "new");
}

TEST_CASE("Git Patch Inspector accepts the standard format-patch signature trailer") {
    const std::string patch = "From 0123456789abcdef0123456789abcdef01234567 Mon Sep 17 00:00:00 2001\n"
                              "From: Example Author <author@example.invalid>\n"
                              "Subject: [PATCH] Update a file\n"
                              "\n"
                              "---\n"
                              " file.txt | 2 +-\n"
                              " 1 file changed, 1 insertion(+), 1 deletion(-)\n"
                              "\n"
                              "diff --git a/file.txt b/file.txt\n"
                              "index 3367afd..f1d2d2b 100644\n"
                              "--- a/file.txt\n"
                              "+++ b/file.txt\n"
                              "@@ -1 +1 @@\n"
                              "-old\n"
                              "+new\n"
                              "-- \n"
                              "2.43.0\n";
    const auto report = report_of(inspect_git_patch(patch, {{"file.txt", "old\n"}}));
    REQUIRE(report.files.size() == 1U);
    CHECK_FALSE(has_finding(report, GitPatchFindingKind::invalid_structure));
    CHECK(report.files[0].preview_available);
    CHECK(report.files[0].preview_text == "new\n");
}

} // namespace
