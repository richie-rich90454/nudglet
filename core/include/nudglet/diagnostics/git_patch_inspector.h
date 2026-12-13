// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <map>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kGitPatchInspectorMaximumPatchBytes = 16U << 20U;
inline constexpr std::size_t kGitPatchInspectorMaximumSourceBytes = 64U << 20U;
inline constexpr std::size_t kGitPatchInspectorMaximumFiles = 2'048U;
inline constexpr std::size_t kGitPatchInspectorMaximumLines = 1'000'000U;
inline constexpr std::size_t kGitPatchInspectorMaximumFindings = 10'000U;
inline constexpr std::size_t kGitPatchInspectorMaximumPreviewBytes = 64U << 20U;

enum class GitPatchFindingKind {
    invalid_structure,
    missing_context,
    whitespace_error,
    conflict_marker,
    unsafe_path,
    path_inconsistency,
    unexpected_binary_change,
    resource_limit
};

enum class GitPatchFindingSeverity { warning, error };

struct GitPatchFinding {
    GitPatchFindingKind kind{GitPatchFindingKind::invalid_structure};
    GitPatchFindingSeverity severity{GitPatchFindingSeverity::error};
    std::string path;
    std::size_t line{}; // One-based patch line; zero means file-level or report-level.
    std::string message;
};

// Keys are repository-relative, slash-separated paths. Values are the exact source bytes
// (UTF-8 text) before the patch is applied. The ordered map keeps previews deterministic.
using GitPatchSourceFiles = std::map<std::string, std::string, std::less<>>;

struct GitPatchInspectorOptions {
    // These paths are known, expected binary changes. Binary contents are never previewed.
    std::set<std::string, std::less<>> expected_binary_paths;
    std::size_t maximum_findings{kGitPatchInspectorMaximumFindings};
    std::size_t maximum_preview_bytes{kGitPatchInspectorMaximumPreviewBytes};
};

struct GitPatchFilePreview {
    std::string old_path; // Empty for additions.
    std::string new_path; // Empty for deletions.
    bool added{};
    bool deleted{};
    bool renamed{};
    bool copied{};
    bool binary{};
    bool preview_available{};
    // Empty for a deletion. This is an in-memory dry-run result; no file is written.
    std::string preview_text;
};

struct GitPatchInspectorReport {
    std::vector<GitPatchFilePreview> files;
    std::vector<GitPatchFinding> findings;
    std::size_t patch_bytes{};
    std::size_t source_bytes{};
    std::size_t preview_bytes{};
    std::size_t error_count{};
    std::size_t warning_count{};
    bool findings_truncated{};
    bool previews_truncated{};
};

// Inspects and dry-runs a bounded Git patch with unified text hunks against caller-supplied source contents.
// The operation is read-only: it never accesses the filesystem or invokes Git. Text hunks are
// applied only when their paths, structure, counts, and source context are valid. Binary patches
// are identified but cannot be previewed. Git extended headers unrelated to text application
// (such as index hashes and file modes) are accepted; combined diffs and binary payload decoding
// are not supported.
[[nodiscard]] OperationResult<GitPatchInspectorReport>
inspect_git_patch(std::string_view patch, const GitPatchSourceFiles& source_files,
                  const GitPatchInspectorOptions& options = {}, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(GitPatchFindingKind kind) noexcept;
[[nodiscard]] std::string_view to_string(GitPatchFindingSeverity severity) noexcept;

} // namespace nudglet::diagnostics
