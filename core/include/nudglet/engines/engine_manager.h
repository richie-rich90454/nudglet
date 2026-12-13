// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

namespace nudglet::engines {

enum class EngineKind {
    tesseract,
    ocr_language_pack,
    ffmpeg,
    whisper_cpp,
    opencv_extensions,
    onnx_runtime,
    local_ai_model,
    other
};

enum class EnginePlatform {
    windows_x64,
    windows_arm64,
    macos_x64,
    macos_arm64,
    linux_x64,
    linux_arm64
};

enum class EngineAvailability {
    installed,
    update_available,
    available,
    catalog_metadata_incomplete,
    installed_release_unlisted,
    unavailable
};

enum class EngineSignatureState {
    not_provided,
    verified,
    verification_unavailable,
    invalid
};

enum class EngineManagerErrorCode {
    invalid_request,
    not_found,
    unavailable,
    unsupported,
    insufficient_disk_space,
    license_not_accepted,
    integrity_failure,
    signature_unavailable,
    conflict,
    io_error,
    permission_denied,
    internal_error
};

struct EngineManagerError {
    EngineManagerErrorCode code{};
    std::string message;
};

template <typename T>
using EngineManagerResult = std::variant<T, EngineManagerError>;

struct EngineLicense {
    // Keep identifiers and terms exactly as supplied by the trusted local catalog. The manager
    // does not infer SPDX identifiers or license terms from an engine's name.
    std::string identifier;
    std::string display_name;
    std::optional<std::string> full_text;
    std::optional<std::string> information_url;
};

struct EngineDependency {
    std::string engine_id;
    // An exact release pin avoids guessing at vendor-specific version ordering.
    std::optional<std::string> exact_version;

    bool operator==(const EngineDependency&) const = default;
};

struct EngineChecksum {
    std::string algorithm;
    std::string hexadecimal_digest;
};

struct EngineSignatureMetadata {
    std::string format;
    std::string expected_signer;
    std::optional<std::string> expected_key_id;
    // This value, when present, pins the detached signature file itself by SHA-256.
    std::optional<std::string> signature_sha256;
};

struct EngineMetadata {
    std::string id;
    EngineKind kind{EngineKind::other};
    std::string display_name;
    std::optional<std::string> description;
    std::optional<std::string> version;
    std::optional<std::uint64_t> package_size_bytes;
    std::optional<std::uint64_t> installed_size_bytes;
    std::optional<EngineLicense> license;
    // Empty vectors mean the catalog explicitly states there are none. nullopt means unknown.
    std::optional<std::vector<EngineDependency>> dependencies;
    std::optional<std::vector<EnginePlatform>> supported_platforms;
    std::optional<std::vector<std::string>> capabilities;
    std::optional<EngineChecksum> checksum;
    std::optional<EngineSignatureMetadata> signature;
};

struct EngineVerificationRecord {
    EngineChecksum checksum;
    EngineSignatureState signature_state{EngineSignatureState::not_provided};
    std::optional<std::string> signer;
};

struct InstalledEngineRecord {
    EngineMetadata metadata;
    std::filesystem::path install_path;
    std::uint64_t installed_size_bytes{};
    EngineVerificationRecord verification;
};

struct EngineInventoryEntry {
    EngineMetadata metadata;
    EngineAvailability availability{EngineAvailability::unavailable};
    std::optional<std::filesystem::path> installed_path;
    std::optional<std::uint64_t> actual_installed_size_bytes;
    std::optional<EngineVerificationRecord> installed_verification;
    std::string availability_explanation;
};

struct EngineSignatureVerification {
    bool verified{};
    std::string signer;
    std::string explanation;
};

// The verifier is supplied by a platform/package integration. It must verify the selected local
// signature against the exact artifact bytes and the signer/key identity pinned by metadata.
// The manager has no built-in vendor trust roots and never treats an unverified signature as valid.
using EngineSignatureVerifier = std::function<EngineManagerResult<EngineSignatureVerification>(
    const std::filesystem::path& artifact, const std::filesystem::path& detached_signature,
    const EngineSignatureMetadata& metadata)>;

struct EngineInstallRequest {
    std::string engine_id;
    std::filesystem::path local_artifact;
    std::optional<std::filesystem::path> local_detached_signature;
    // Must exactly match the catalog license identifier when the engine has a license.
    std::optional<std::string> accepted_license_identifier;
};

struct EngineInstallPlan {
    std::uint64_t plan_token{};
    std::string engine_id;
    std::string version;
    std::filesystem::path local_artifact;
    std::optional<std::filesystem::path> local_detached_signature;
    std::uint64_t artifact_size_bytes{};
    std::uint64_t required_free_space_bytes{};
    EngineChecksum checksum;
    EngineSignatureState signature_state{EngineSignatureState::not_provided};
    std::optional<std::string> verified_signer;
    std::optional<EngineLicense> license_to_display;
};

struct EngineRemovePlan {
    std::uint64_t plan_token{};
    std::string engine_id;
    std::string installed_version;
    std::filesystem::path install_path;
    std::uint64_t reclaimable_bytes{};
};

struct EngineActivation {
    std::string engine_id;
    std::string version;
    // The store owns the concrete library/model handle. Keep this lease alive for as long as
    // consumers use the engine; removal is refused while a lease is alive.
    std::shared_ptr<void> handle;

    template <typename T>
    [[nodiscard]] std::shared_ptr<T> as() const noexcept {
        return std::static_pointer_cast<T>(handle);
    }
};

// Platform- or package-specific store. Implementations must only use the supplied local package,
// never access the network or spawn installers. Installations must be transactional, verify the
// digest again over the exact bytes consumed (to close the manager's preflight/use race), prevent
// archive path traversal, and confine every managed path beneath install_root().
class EngineStore {
  public:
    virtual ~EngineStore() = default;
    [[nodiscard]] virtual std::filesystem::path install_root() const = 0;
    [[nodiscard]] virtual EngineManagerResult<std::vector<InstalledEngineRecord>>
    list_installed() const = 0;
    [[nodiscard]] virtual EngineManagerResult<InstalledEngineRecord>
    install(const EngineInstallPlan& plan, const EngineMetadata& metadata) = 0;
    [[nodiscard]] virtual EngineManagerResult<bool>
    remove(const EngineRemovePlan& plan) = 0;
    [[nodiscard]] virtual EngineManagerResult<std::shared_ptr<void>>
    activate(const InstalledEngineRecord& installed) = 0;
};

struct EngineManagerOptions {
    std::uint64_t free_space_reserve_bytes{256ULL << 20U};
    EngineSignatureVerifier signature_verifier;
    // Injectable disk query keeps policy deterministic for native adapters and focused tests.
    std::function<EngineManagerResult<std::uint64_t>(const std::filesystem::path&)> available_space;
};

class EngineManager final {
  public:
    explicit EngineManager(std::shared_ptr<EngineStore> store = {}, EngineManagerOptions options = {});

    // Entries must come from a locally trusted catalog source. The manager does not fetch,
    // resolve, or silently update catalog records. Replacing the catalog invalidates pending plans.
    [[nodiscard]] EngineManagerResult<bool> replace_catalog(std::vector<EngineMetadata> entries);
    [[nodiscard]] EngineManagerResult<std::vector<EngineInventoryEntry>> list_engines() const;

    // Planning verifies local package bytes, metadata, license acknowledgement, signature policy,
    // dependencies, platform support, and peak disk requirements. It performs no writes.
    [[nodiscard]] EngineManagerResult<EngineInstallPlan> plan_install(const EngineInstallRequest& request);
    // Calling this method is the explicit user-confirmed install action. A plan is single-use.
    [[nodiscard]] EngineManagerResult<InstalledEngineRecord> execute_install(const EngineInstallPlan& plan);

    [[nodiscard]] EngineManagerResult<EngineRemovePlan> plan_remove(std::string_view engine_id);
    // Calling this method is the explicit user-confirmed removal action. A plan is single-use.
    [[nodiscard]] EngineManagerResult<bool> execute_remove(const EngineRemovePlan& plan);

    // No engine is loaded by catalog listing or construction. This call lazily activates an
    // installed engine and shares its lease with concurrent callers.
    [[nodiscard]] EngineManagerResult<EngineActivation> activate(std::string_view engine_id);

    // Resolves an exact capability on an installed engine of the requested kind, then lazily
    // activates the unique match. This consults installed records only: it never guesses between
    // providers, consults catalog availability as a fallback, downloads, or installs an engine.
    [[nodiscard]] EngineManagerResult<EngineActivation>
    activate_capability(EngineKind kind, std::string_view exact_capability);

    [[nodiscard]] static std::optional<EnginePlatform> current_platform() noexcept;

  private:
    struct PendingInstall {
        EngineInstallPlan plan;
        EngineMetadata metadata;
    };
    struct PendingRemove {
        EngineRemovePlan plan;
    };
    struct ActivationState {
        bool loading{};
        std::weak_ptr<void> handle;
        std::condition_variable ready;
    };

    [[nodiscard]] EngineManagerResult<std::vector<InstalledEngineRecord>> installed_records() const;
    [[nodiscard]] EngineManagerResult<EngineMetadata> catalog_entry(std::string_view engine_id) const;
    [[nodiscard]] EngineManagerResult<std::uint64_t> query_available_space(const std::filesystem::path& path) const;
    [[nodiscard]] EngineManagerResult<EngineActivation>
    activate_installed(const InstalledEngineRecord& installed);

    std::shared_ptr<EngineStore> store_;
    EngineManagerOptions options_;
    mutable std::shared_mutex mutation_mutex_;
    mutable std::mutex state_mutex_;
    std::unordered_map<std::string, EngineMetadata> catalog_;
    std::unordered_map<std::uint64_t, PendingInstall> pending_installs_;
    std::unordered_map<std::uint64_t, PendingRemove> pending_removals_;
    std::unordered_map<std::string, std::shared_ptr<ActivationState>> activations_;
    std::uint64_t next_plan_token_{1U};
};

[[nodiscard]] std::string_view to_string(EngineKind value) noexcept;
[[nodiscard]] std::string_view to_string(EnginePlatform value) noexcept;
[[nodiscard]] std::string_view to_string(EngineAvailability value) noexcept;
[[nodiscard]] std::string_view to_string(EngineSignatureState value) noexcept;
[[nodiscard]] std::string_view to_string(EngineManagerErrorCode value) noexcept;

} // namespace nudglet::engines
