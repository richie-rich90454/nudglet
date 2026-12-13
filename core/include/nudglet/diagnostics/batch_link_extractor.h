// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <filesystem>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kBatchLinkMaximumSources = 256U;
inline constexpr std::size_t kBatchLinkMaximumSourceBytes = 16U << 20U;
inline constexpr std::size_t kBatchLinkMaximumInputBytes = 64U << 20U;
inline constexpr std::size_t kBatchLinkMaximumCandidates = 100'000U;
inline constexpr std::size_t kBatchLinkMaximumUrls = 20'000U;
inline constexpr std::size_t kBatchLinkMaximumUrlBytes = 8U << 10U;
inline constexpr std::size_t kBatchLinkMaximumPathBytes = 4'096U;
inline constexpr std::size_t kBatchLinkMaximumSourceNameBytes = 4'096U;
inline constexpr std::size_t kBatchLinkMaximumResultBytes = 16U << 20U;
inline constexpr std::size_t kBatchLinkMaximumOutputBytes = 16U << 20U;

struct BatchLinkTextSource {
    // A caller-provided label for diagnostics and exports. Empty labels receive input-N names.
    std::string name;
    std::string_view text;
};

struct BatchLinkExtractOptions {
    std::size_t maximum_sources{kBatchLinkMaximumSources};
    std::size_t maximum_source_bytes{kBatchLinkMaximumSourceBytes};
    std::size_t maximum_input_bytes{kBatchLinkMaximumInputBytes};
    std::size_t maximum_candidates{kBatchLinkMaximumCandidates};
    std::size_t maximum_urls{kBatchLinkMaximumUrls};
    std::size_t maximum_result_bytes{8U << 20U};
};

struct BatchLinkEntry {
    // Canonical HTTP(S) URL returned by the Link Rescue normalizer.
    std::string url;
    std::size_t occurrences{1U};
    std::string first_source;
    // Zero-based byte offset into first_source's input text.
    std::size_t first_byte_offset{};
};

struct BatchLinkReport {
    std::vector<BatchLinkEntry> links;
    std::size_t sources_processed{};
    std::size_t input_bytes{};
    // Includes candidates that were invalid URLs and therefore omitted from links.
    std::size_t candidates_seen{};
    std::size_t invalid_candidates{};
    std::size_t duplicates_removed{};
};

// Finds absolute HTTP(S) links and www.-prefixed links in UTF-8 text. URL punctuation at the
// end of prose is trimmed conservatively; www. links are interpreted as HTTPS. Candidates are
// normalized with Link Rescue's default tracking-parameter cleanup, and duplicate canonical URLs
// retain their first source and byte offset. Invalid URL candidates are counted and skipped;
// malformed UTF-8 or exceeded limits reject the operation. This scans literal text and does not
// interpret HTML entities.
[[nodiscard]] OperationResult<BatchLinkReport>
extract_batch_links(std::span<const BatchLinkTextSource> sources, const BatchLinkExtractOptions& options = {},
                    std::stop_token cancellation = {});

// Reads only explicitly selected regular files with supported text extensions: txt, md, markdown,
// rst, adoc, log, json, jsonc, yaml, yml, toml, ini, cfg, conf, properties, xml, html, htm, csv, tsv,
// js, jsx, ts, tsx, css, py, c, cc, cpp, h, hpp, rs, go, java, sql, sh, ps1, and bat. Final-component
// symlinks and Windows reparse points are rejected; directories and binary/invalid-UTF-8 files are
// not scanned. Reads are bounded while streaming, and no files are modified or followed recursively.
[[nodiscard]] OperationResult<BatchLinkReport>
extract_batch_links_from_files(std::span<const std::filesystem::path> files,
                               const BatchLinkExtractOptions& options = {},
                               std::stop_token cancellation = {});

enum class BatchLinkExportFormat { plain_text, csv, json, markdown };

struct BatchLinkExportOptions {
    std::size_t maximum_output_bytes{kBatchLinkMaximumOutputBytes};
};

// Serializes an extraction report as one URL per line, CSV, JSON, or a Markdown list. Export
// validates public report data and bounds the complete serialized result before returning it. CSV
// text cells with spreadsheet formula prefixes receive a leading apostrophe to keep them inert.
[[nodiscard]] OperationResult<std::string> export_batch_links(const BatchLinkReport& report,
                                                              BatchLinkExportFormat format,
                                                              const BatchLinkExportOptions& options = {},
                                                              std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(BatchLinkExportFormat format) noexcept;

} // namespace nudglet::diagnostics
