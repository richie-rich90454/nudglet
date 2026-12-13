// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <filesystem>
#include <memory>
#include <variant>

namespace nudglet::platform {

// File extensions are selected by trusted code. No caller-provided text is ever used in a child name.
enum class TemporaryArtifactKind { opaque, pdf, png, jpeg, json, text, wav };

// Owns a private, randomized directory inside an existing per-user application data directory.
// The root and every directory component must be real directories (not symlinks or reparse points).
// File paths are randomized and intentionally left absent so output producers that require a new
// destination can use them. Child directories are created immediately with private permissions.
class PrivateTemporaryWorkspace final {
  public:
    PrivateTemporaryWorkspace() noexcept = default;
    ~PrivateTemporaryWorkspace() noexcept;

    PrivateTemporaryWorkspace(PrivateTemporaryWorkspace&& other) noexcept;
    PrivateTemporaryWorkspace& operator=(PrivateTemporaryWorkspace&& other) noexcept;

    PrivateTemporaryWorkspace(const PrivateTemporaryWorkspace&) = delete;
    PrivateTemporaryWorkspace& operator=(const PrivateTemporaryWorkspace&) = delete;

    [[nodiscard]] static OperationResult<PrivateTemporaryWorkspace>
    create(const std::filesystem::path& per_user_application_data_root);

    [[nodiscard]] const std::filesystem::path& directory() const noexcept;

    // Returns a newly generated, non-existing path directly beneath this workspace. The extension
    // comes only from TemporaryArtifactKind; arbitrary input strings cannot become path components.
    [[nodiscard]] OperationResult<std::filesystem::path>
    allocate_file_path(TemporaryArtifactKind kind = TemporaryArtifactKind::opaque);

    // Creates and returns a randomized private directory directly beneath this workspace.
    [[nodiscard]] OperationResult<std::filesystem::path> create_child_directory();

    // Performs bounded cleanup now and reports any failure. The destructor always makes a
    // best-effort retry; cleanup never follows symlinks or Windows reparse points. A workspace
    // exceeding traversal limits is left partially intact so callers can report or remediate it.
    [[nodiscard]] OperationResult<std::monostate> cleanup();

  private:
    struct State;
    explicit PrivateTemporaryWorkspace(std::unique_ptr<State> state) noexcept;

    std::unique_ptr<State> state_;
};

} // namespace nudglet::platform
