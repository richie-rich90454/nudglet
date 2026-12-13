// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/engines/engine_manager.h"

#include <mutex>
#include <string>
#include <unordered_map>

namespace nudglet::engines {

inline constexpr std::size_t kLocalEngineMaximumPackageBytes = 128U << 20U;
inline constexpr std::size_t kLocalEngineMaximumArchiveEntries = 20'000U;
inline constexpr std::uint64_t kLocalEngineMaximumEntryBytes = 256ULL << 20U;
inline constexpr std::uint64_t kLocalEngineMaximumExpandedBytes = 512ULL << 20U;
inline constexpr std::size_t kLocalEngineMaximumManifestBytes = 2U << 20U;

// A read-only view of an installed engine directory. It deliberately provides no loader API;
// worker processes may use the path to read data, while the manager controls the lifetime lease.
class InstalledEngineDirectoryLease final {
  public:
    InstalledEngineDirectoryLease(std::filesystem::path path, EngineMetadata metadata);

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }
    [[nodiscard]] const EngineMetadata& metadata() const noexcept { return metadata_; }

  private:
    std::filesystem::path path_;
    EngineMetadata metadata_;
};

// Local-only archive-backed implementation of EngineStore. Packages are read into bounded memory,
// inspected and extracted with the archive safety layer, then committed as an atomic directory
// tree with an integrity-protected manifest. It never downloads packages or executes/dlopen's them.
class LocalArchiveEngineStore final : public EngineStore {
  public:
    explicit LocalArchiveEngineStore(std::filesystem::path root);

    [[nodiscard]] std::filesystem::path install_root() const override;
    [[nodiscard]] EngineManagerResult<std::vector<InstalledEngineRecord>> list_installed() const override;
    [[nodiscard]] EngineManagerResult<InstalledEngineRecord>
    install(const EngineInstallPlan& plan, const EngineMetadata& metadata) override;
    [[nodiscard]] EngineManagerResult<bool> remove(const EngineRemovePlan& plan) override;
    [[nodiscard]] EngineManagerResult<std::shared_ptr<void>>
    activate(const InstalledEngineRecord& installed) override;

  private:
    [[nodiscard]] EngineManagerResult<std::string> store_identity(bool create_if_missing) const;

    std::filesystem::path root_;
    mutable std::mutex mutex_;
    mutable std::unordered_map<std::string, std::weak_ptr<void>> active_leases_;
};

} // namespace nudglet::engines
