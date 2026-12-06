// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kMarkdownAssetAuditMaximumFiles = 20'000;
inline constexpr std::size_t kMarkdownAssetAuditMaximumEntries = 100'000;
inline constexpr std::size_t kMarkdownAssetAuditMaximumFileBytes = 1U << 20U;
inline constexpr std::size_t kMarkdownAssetAuditMaximumTotalBytes = 64U << 20U;
inline constexpr std::size_t kMarkdownAssetAuditMaximumLines = 100'000;
inline constexpr std::size_t kMarkdownAssetAuditMaximumFindings = 10'000;
inline constexpr std::size_t kMarkdownAssetAuditMaximumReferences = 200'000;

enum class MarkdownAssetFindingKind {
    missing_image,
    broken_relative_link,
    path_case_mismatch,
    missing_anchor,
    unused_asset,
    duplicate_reference
};

struct MarkdownAssetAuditOptions {
    std::size_t maximum_markdown_files = kMarkdownAssetAuditMaximumFiles;
    std::size_t maximum_directory_entries = kMarkdownAssetAuditMaximumEntries;
    std::size_t maximum_markdown_file_bytes = kMarkdownAssetAuditMaximumFileBytes;
    std::size_t maximum_total_markdown_bytes = kMarkdownAssetAuditMaximumTotalBytes;
    std::size_t maximum_lines = kMarkdownAssetAuditMaximumLines;
    std::size_t maximum_findings = kMarkdownAssetAuditMaximumFindings;
    std::size_t maximum_references = kMarkdownAssetAuditMaximumReferences;
};

struct MarkdownAssetFinding {
    MarkdownAssetFindingKind kind{MarkdownAssetFindingKind::broken_relative_link};
    std::string source_path;
    std::string target;
    std::size_t line{};
    std::string explanation;
};

struct MarkdownAssetAuditReport {
    std::size_t markdown_files_scanned{};
    std::size_t image_assets_scanned{};
    std::size_t references_scanned{};
    std::vector<MarkdownAssetFinding> findings;
    std::vector<std::string> limitations;
    bool findings_truncated{};
    bool references_truncated{};
};

[[nodiscard]] OperationResult<MarkdownAssetAuditReport>
audit_markdown_project(const std::filesystem::path& root, const MarkdownAssetAuditOptions& options = {},
                       std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(MarkdownAssetFindingKind kind) noexcept;

} // namespace nudglet::diagnostics
