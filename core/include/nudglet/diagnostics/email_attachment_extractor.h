// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <stop_token>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kEmailAttachmentMaximumInputFileBytes = 128U << 20U;
inline constexpr std::size_t kEmailAttachmentMaximumMessages = 100'000U;
inline constexpr std::size_t kEmailAttachmentMaximumParts = 200'000U;
inline constexpr std::size_t kEmailAttachmentMaximumHeaders = 10'000U;
inline constexpr std::size_t kEmailAttachmentMaximumHeaderBytes = 1U << 20U;
inline constexpr std::size_t kEmailAttachmentMaximumHeaderLineBytes = 64U << 10U;
// Maximum recursive MIME depth; encapsulated message roots consume one level too.
inline constexpr std::size_t kEmailAttachmentMaximumDepth = 16U;
inline constexpr std::uint64_t kEmailAttachmentMaximumBytes = 256ULL << 20U;
inline constexpr std::uint64_t kEmailAttachmentMaximumBatchBytes = 2ULL << 30U;
inline constexpr std::uint64_t kEmailAttachmentMaximumNestedEntityBytes = 128ULL << 20U;
inline constexpr std::uint64_t kEmailAttachmentMaximumTotalNestedEntityBytes = 1ULL << 30U;
inline constexpr std::size_t kEmailAttachmentMaximumRecords = 200'000U;
inline constexpr std::size_t kEmailAttachmentMaximumManifestBytes = 64U << 20U;

struct EmailAttachmentSourceReference {
    // Basename only, so the generated manifest does not disclose an input's local directory.
    std::string source_filename;
    // One-based input order in the extraction batch; distinguishes equal basenames.
    std::size_t input_number{};
    // One-based message number within source_filename.
    std::size_t message_number{};
    std::string message_id;
};

struct EmailAttachmentRecord {
    // One-based order of this attachment in the entire batch.
    std::size_t attachment_number{};
    EmailAttachmentSourceReference source;
    // One-based MIME entity number in depth-first traversal of the source message.
    std::size_t part_number{};
    std::string original_filename;
    std::string output_filename;
    std::string content_type;
    std::string transfer_encoding;
    std::uint64_t size{};
    std::string sha256;
    // One-based attachment number of the first byte-identical attachment, when duplicated.
    std::optional<std::size_t> duplicate_of_attachment;
};

struct EmailAttachmentManifest {
    std::uint32_t version{1U};
    std::vector<EmailAttachmentRecord> attachments;
    std::size_t unique_attachment_count{};
    std::uint64_t unique_bytes_written{};
    // SHA-256 of the canonical compact manifest JSON with this field omitted.
    std::string sha256;
};

struct EmailAttachmentExtractorOptions {
    std::vector<std::filesystem::path> input_files;
    // Must be an existing ordinary directory. Files are created there and never replace existing files.
    std::filesystem::path output_directory;
    std::string manifest_filename{"attachments-manifest.json"};
    std::uint64_t maximum_total_input_bytes{512ULL << 20U};
    std::size_t maximum_input_file_bytes{64U << 20U};
    std::size_t maximum_messages{10'000U};
    std::size_t maximum_mime_parts{20'000U};
    std::size_t maximum_headers{2'000U};
    std::size_t maximum_header_bytes{256U << 10U};
    std::size_t maximum_header_line_bytes{16U << 10U};
    std::size_t maximum_nesting_depth{8U};
    std::uint64_t maximum_attachment_bytes{64ULL << 20U};
    std::uint64_t maximum_total_attachment_bytes{512ULL << 20U};
    // Decoded bytes retained while traversing an attached message or attached multipart container.
    // Nested container bytes are cumulative across the complete extraction batch.
    std::uint64_t maximum_nested_entity_bytes{32ULL << 20U};
    std::uint64_t maximum_total_nested_entity_bytes{256ULL << 20U};
    std::size_t maximum_records{20'000U};
    std::size_t maximum_manifest_bytes{16U << 20U};
};

struct EmailAttachmentExtractionReport {
    EmailAttachmentManifest manifest;
    std::filesystem::path manifest_path;
    std::size_t messages_scanned{};
    std::size_t unique_attachments_written{};
    std::size_t duplicate_attachments{};
};

// Extracts MIME attachments from a batch of EML files or mbox mailboxes, traversing attached
// multipart containers and encapsulated message/rfc822 entities within the configured limits.
// Mboxrd-escaped body separators are restored before MIME parsing. Each unique payload and the
// manifest are created as new files with exclusive creation; existing paths are never overwritten.
// SHA-256 is recorded for each payload and verified by rereading the created file before the
// manifest is committed. The existing output directory must be an ordinary non-symlink directory.
[[nodiscard]] OperationResult<EmailAttachmentExtractionReport>
extract_email_attachments(const EmailAttachmentExtractorOptions& options,
                          std::stop_token cancellation = {});

// Serializes a versioned deterministic JSON manifest and calculates its self-checksum.
[[nodiscard]] OperationResult<std::string>
serialize_email_attachment_manifest(EmailAttachmentManifest& manifest,
                                    std::size_t maximum_bytes = kEmailAttachmentMaximumManifestBytes);

// Parses a bounded manifest, verifies its self-checksum, and validates attachment references.
[[nodiscard]] OperationResult<EmailAttachmentManifest>
parse_email_attachment_manifest(const std::string& json,
                                std::size_t maximum_records = kEmailAttachmentMaximumRecords,
                                std::size_t maximum_bytes = kEmailAttachmentMaximumManifestBytes);

// Rehashes each unique payload named by a validated manifest. Symlinks and non-regular files are
// rejected. Returns true only when size and SHA-256 match every unique attachment record.
[[nodiscard]] OperationResult<bool>
verify_email_attachment_manifest_files(const EmailAttachmentManifest& manifest,
                                       const std::filesystem::path& output_directory,
                                       std::uint64_t maximum_file_bytes = kEmailAttachmentMaximumBytes,
                                       std::stop_token cancellation = {});

} // namespace nudglet::diagnostics
