// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/local_network_drop.h"

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace nudglet::diagnostics {

// A file-backed receiver for Local Network Drop and Cross-Device Handoff. The caller chooses
// an existing destination directory; the received manifest name is reduced to a safe basename
// inside that directory and can never select a parent path. A randomized exclusive staging file
// is created in the same directory with owner-only access, streamed with bounded memory, and
// renamed into place only after exact length and SHA-256 verification. Existing files are never
// replaced. `discard()` removes the uncommitted staging entry; filesystem-level secure erasure
// cannot be guaranteed on copy-on-write, journaled, or solid-state storage.
//
// The destination directory must be absolute, existing, and contain no symlink/reparse-point
// component. POSIX uses directory-relative no-follow operations. Windows retains a directory
// handle and commits by handle-relative no-replace rename; creation of the staging entry uses the
// resolved local directory path. Non-ASCII display-name bytes are replaced with underscores in
// the output basename to keep the resulting name portable across filesystems.
class PrivateFileLocalDropStagingSink final : public LocalDropStagingSink {
  public:
    struct Impl;

    [[nodiscard]] static OperationResult<std::unique_ptr<PrivateFileLocalDropStagingSink>> create(
        std::filesystem::path destination_directory,
        std::uint64_t maximum_payload_bytes = kLocalDropMaximumTransferBytes);

    PrivateFileLocalDropStagingSink(PrivateFileLocalDropStagingSink&&) noexcept;
    PrivateFileLocalDropStagingSink& operator=(PrivateFileLocalDropStagingSink&&) noexcept;
    ~PrivateFileLocalDropStagingSink() override;
    PrivateFileLocalDropStagingSink(const PrivateFileLocalDropStagingSink&) = delete;
    PrivateFileLocalDropStagingSink& operator=(const PrivateFileLocalDropStagingSink&) = delete;

    [[nodiscard]] OperationResult<bool> begin(const LocalDropManifest& manifest) override;
    [[nodiscard]] OperationResult<bool> append(std::span<const std::uint8_t> bytes) override;
    [[nodiscard]] OperationResult<bool> commit() override;
    void discard() noexcept override;

    // Set only after a successful no-overwrite commit.
    [[nodiscard]] std::optional<std::filesystem::path> committed_path() const;

  private:
    explicit PrivateFileLocalDropStagingSink(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace nudglet::diagnostics
