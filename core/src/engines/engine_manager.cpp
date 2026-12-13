// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/engine_manager.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <fstream>
#include <limits>
#include <set>
#include <system_error>
#include <utility>

namespace nudglet::engines {
namespace {

constexpr std::size_t kMaximumCatalogEntries = 4'096U;
constexpr std::size_t kMaximumMetadataStringBytes = 4'096U;
constexpr std::size_t kMaximumLicenseTextBytes = 1U << 20U;
constexpr std::size_t kMaximumCollectionEntries = 1'024U;
constexpr std::size_t kHashBufferBytes = 1U << 20U;

[[nodiscard]] EngineManagerError error(EngineManagerErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool is_ascii_identifier(std::string_view value) noexcept {
    if (value.empty() || value.size() > 128U || value.front() < 'a' || value.front() > 'z') {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.';
    });
}

[[nodiscard]] bool is_valid_engine_kind(EngineKind kind) noexcept {
    switch (kind) {
    case EngineKind::tesseract:
    case EngineKind::ocr_language_pack:
    case EngineKind::ffmpeg:
    case EngineKind::whisper_cpp:
    case EngineKind::opencv_extensions:
    case EngineKind::onnx_runtime:
    case EngineKind::local_ai_model:
    case EngineKind::other:
        return true;
    }
    return false;
}

[[nodiscard]] bool valid_plain_text(const std::string& value, std::size_t maximum = kMaximumMetadataStringBytes) {
    return !value.empty() && value.size() <= maximum && value.find('\0') == std::string::npos;
}

[[nodiscard]] bool valid_https_url(const std::string& value) {
    constexpr std::string_view prefix = "https://";
    if (value.size() <= prefix.size() || value.size() > 2'048U || value.find('\0') != std::string::npos ||
        value.find_first_of("\r\n\\") != std::string::npos || value.compare(0U, prefix.size(), prefix) != 0) {
        return false;
    }
    const auto authority_end = value.find_first_of("/?#", prefix.size());
    const auto authority = value.substr(prefix.size(), authority_end == std::string::npos
                                                           ? std::string::npos
                                                           : authority_end - prefix.size());
    return !authority.empty() && authority.find('@') == std::string::npos;
}

[[nodiscard]] bool is_hex_digest(std::string_view digest) noexcept {
    return digest.size() == 64U && std::all_of(digest.begin(), digest.end(), [](char ch) {
        return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f') || (ch >= 'A' && ch <= 'F');
    });
}

[[nodiscard]] bool valid_sha256(const EngineChecksum& checksum) noexcept {
    constexpr std::string_view sha256_name = "sha256";
    if (checksum.algorithm.size() != sha256_name.size() || !is_hex_digest(checksum.hexadecimal_digest)) {
        return false;
    }
    return std::equal(checksum.algorithm.begin(), checksum.algorithm.end(), sha256_name.begin(),
                      [](unsigned char lhs, unsigned char rhs) {
                          return static_cast<unsigned char>(std::tolower(lhs)) == rhs;
                      });
}

[[nodiscard]] EngineManagerResult<std::string> sha256_file(const std::filesystem::path& path) {
    std::error_code filesystem_error;
    const auto link_status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(link_status) || !std::filesystem::is_regular_file(link_status)) {
        return error(EngineManagerErrorCode::invalid_request,
                     "The selected package or signature must be a regular, non-symlink local file.");
    }
    std::ifstream input(path, std::ios::binary);
    if (!input) {
        return error(EngineManagerErrorCode::permission_denied,
                     "The selected local package could not be opened for integrity verification.");
    }
    using DigestContext = std::unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)>;
    DigestContext context(EVP_MD_CTX_new(), &EVP_MD_CTX_free);
    if (!context || EVP_DigestInit_ex(context.get(), EVP_sha256(), nullptr) != 1) {
        return error(EngineManagerErrorCode::internal_error, "SHA-256 integrity verification could not be initialized.");
    }
    std::array<char, kHashBufferBytes> buffer{};
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0 && EVP_DigestUpdate(context.get(), buffer.data(), static_cast<std::size_t>(count)) != 1) {
            return error(EngineManagerErrorCode::internal_error, "SHA-256 integrity verification failed.");
        }
    }
    if (!input.eof()) {
        return error(EngineManagerErrorCode::io_error, "The selected local package could not be read completely.");
    }
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int digest_bytes = 0U;
    if (EVP_DigestFinal_ex(context.get(), digest.data(), &digest_bytes) != 1 || digest_bytes != 32U) {
        return error(EngineManagerErrorCode::internal_error, "SHA-256 integrity verification could not be finalized.");
    }
    constexpr char digits[] = "0123456789abcdef";
    std::string output;
    output.resize(64U);
    for (std::size_t index = 0U; index < 32U; ++index) {
        output[index * 2U] = digits[digest[index] >> 4U];
        output[index * 2U + 1U] = digits[digest[index] & 0x0fU];
    }
    return output;
}

[[nodiscard]] bool digest_matches(std::string_view actual, std::string_view expected) noexcept {
    if (actual.size() != 64U || expected.size() != 64U) {
        return false;
    }
    std::array<unsigned char, 64U> normalized_actual{};
    std::array<unsigned char, 64U> normalized_expected{};
    std::transform(actual.begin(), actual.end(), normalized_actual.begin(), [](unsigned char ch) {
        return static_cast<unsigned char>(std::tolower(ch));
    });
    std::transform(expected.begin(), expected.end(), normalized_expected.begin(), [](unsigned char ch) {
        return static_cast<unsigned char>(std::tolower(ch));
    });
    return CRYPTO_memcmp(normalized_actual.data(), normalized_expected.data(), normalized_actual.size()) == 0;
}

[[nodiscard]] EngineManagerResult<std::uint64_t> local_file_size(const std::filesystem::path& path) {
    std::error_code filesystem_error;
    const auto link_status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(link_status) || !std::filesystem::is_regular_file(link_status)) {
        return error(EngineManagerErrorCode::invalid_request,
                     "The selected package must be a regular, non-symlink local file.");
    }
    const auto size = std::filesystem::file_size(path, filesystem_error);
    if (filesystem_error) {
        return error(EngineManagerErrorCode::io_error, "The selected local package size could not be read.");
    }
    return size;
}

[[nodiscard]] EngineManagerResult<std::filesystem::path>
canonical_existing_file(const std::filesystem::path& path, std::string_view purpose) {
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) {
        return error(EngineManagerErrorCode::invalid_request,
                     "The selected " + std::string(purpose) + " must be a regular, non-symlink local file.");
    }
    const auto canonical = std::filesystem::canonical(path, filesystem_error);
    if (filesystem_error) {
        return error(EngineManagerErrorCode::io_error,
                     "The selected " + std::string(purpose) + " could not be resolved safely.");
    }
    return canonical;
}

[[nodiscard]] bool path_is_within(const std::filesystem::path& root, const std::filesystem::path& candidate) {
    std::error_code filesystem_error;
    const auto canonical_root = std::filesystem::weakly_canonical(root, filesystem_error);
    if (filesystem_error) {
        return false;
    }
    const auto canonical_candidate = std::filesystem::weakly_canonical(candidate, filesystem_error);
    if (filesystem_error) {
        return false;
    }
    const auto relative = canonical_candidate.lexically_relative(canonical_root);
    if (relative.empty() || relative == "." || relative.is_absolute()) {
        return false;
    }
    const auto first = *relative.begin();
    return first != "..";
}

[[nodiscard]] bool valid_metadata(const EngineMetadata& metadata, std::string& explanation) {
    if (!is_ascii_identifier(metadata.id) || !valid_plain_text(metadata.display_name, 256U)) {
        explanation = "Engine identifiers and display names must be non-empty bounded text.";
        return false;
    }
    if (metadata.description && metadata.description->size() > kMaximumMetadataStringBytes) {
        explanation = "Engine descriptions exceed the catalog text limit.";
        return false;
    }
    if (metadata.version && !valid_plain_text(*metadata.version, 128U)) {
        explanation = "Engine versions must be non-empty bounded text when supplied.";
        return false;
    }
    if ((metadata.package_size_bytes && *metadata.package_size_bytes == 0U) ||
        (metadata.installed_size_bytes && *metadata.installed_size_bytes == 0U)) {
        explanation = "Catalog sizes must be positive when supplied.";
        return false;
    }
    if (metadata.license) {
        const auto& license = *metadata.license;
        if (!valid_plain_text(license.identifier, 256U) || !valid_plain_text(license.display_name, 512U) ||
            (license.full_text && license.full_text->size() > kMaximumLicenseTextBytes) ||
            (license.information_url && !valid_https_url(*license.information_url))) {
            explanation = "License metadata is malformed or exceeds the display limit.";
            return false;
        }
    }
    if (metadata.dependencies) {
        if (metadata.dependencies->size() > kMaximumCollectionEntries) {
            explanation = "The dependency list exceeds the catalog limit.";
            return false;
        }
        std::set<std::string> unique;
        for (const auto& dependency : *metadata.dependencies) {
            if (!is_ascii_identifier(dependency.engine_id) || dependency.engine_id == metadata.id ||
                (dependency.exact_version && !valid_plain_text(*dependency.exact_version, 128U)) ||
                !unique.insert(dependency.engine_id).second) {
                explanation = "The dependency list contains an invalid, duplicate, or self-referencing engine.";
                return false;
            }
        }
    }
    if (metadata.supported_platforms) {
        if (metadata.supported_platforms->size() > 16U) {
            explanation = "The supported-platform list exceeds the catalog limit.";
            return false;
        }
        std::set<EnginePlatform> unique;
        for (const auto platform : *metadata.supported_platforms) {
            if (!unique.insert(platform).second) {
                explanation = "The supported-platform list contains a duplicate.";
                return false;
            }
        }
    }
    if (metadata.capabilities) {
        if (metadata.capabilities->size() > kMaximumCollectionEntries) {
            explanation = "The capability list exceeds the catalog limit.";
            return false;
        }
        std::set<std::string> unique;
        for (const auto& capability : *metadata.capabilities) {
            if (!valid_plain_text(capability, 256U) || !unique.insert(capability).second) {
                explanation = "The capability list contains an invalid or duplicate value.";
                return false;
            }
        }
    }
    if (metadata.checksum && !valid_sha256(*metadata.checksum)) {
        explanation = "Only a well-formed SHA-256 package checksum is accepted.";
        return false;
    }
    if (metadata.signature) {
        const auto& signature = *metadata.signature;
        if (!valid_plain_text(signature.format, 64U) || !valid_plain_text(signature.expected_signer, 512U) ||
            (signature.expected_key_id && !valid_plain_text(*signature.expected_key_id, 512U)) ||
            (signature.signature_sha256 && !is_hex_digest(*signature.signature_sha256))) {
            explanation = "Signature metadata is incomplete or malformed.";
            return false;
        }
    }
    explanation.clear();
    return true;
}

[[nodiscard]] bool complete_for_install(const EngineMetadata& metadata, std::string& explanation) {
    if (!metadata.version || !metadata.installed_size_bytes || !metadata.license || !metadata.dependencies ||
        !metadata.supported_platforms || !metadata.checksum) {
        explanation = "Release version, installed size, license, dependency list, platform list, and SHA-256 checksum are required.";
        return false;
    }
    if (!metadata.capabilities) {
        explanation = "The catalog has not resolved the engine capabilities.";
        return false;
    }
    if (metadata.supported_platforms->empty()) {
        explanation = "The catalog does not declare any supported platform for this release.";
        return false;
    }
    if (!valid_sha256(*metadata.checksum)) {
        explanation = "The catalog does not provide a valid SHA-256 package checksum.";
        return false;
    }
    explanation.clear();
    return true;
}

[[nodiscard]] bool same_license(const std::optional<EngineLicense>& lhs,
                                const std::optional<EngineLicense>& rhs) noexcept {
    if (lhs.has_value() != rhs.has_value()) {
        return false;
    }
    if (!lhs) {
        return true;
    }
    return lhs->identifier == rhs->identifier && lhs->display_name == rhs->display_name &&
           lhs->full_text == rhs->full_text && lhs->information_url == rhs->information_url;
}

[[nodiscard]] bool same_public_plan(const EngineInstallPlan& lhs, const EngineInstallPlan& rhs) noexcept {
    return lhs.plan_token == rhs.plan_token && lhs.engine_id == rhs.engine_id && lhs.version == rhs.version &&
           lhs.local_artifact == rhs.local_artifact && lhs.local_detached_signature == rhs.local_detached_signature &&
           lhs.artifact_size_bytes == rhs.artifact_size_bytes &&
           lhs.required_free_space_bytes == rhs.required_free_space_bytes &&
           lhs.checksum.algorithm == rhs.checksum.algorithm &&
           lhs.checksum.hexadecimal_digest == rhs.checksum.hexadecimal_digest &&
           lhs.signature_state == rhs.signature_state && lhs.verified_signer == rhs.verified_signer &&
           same_license(lhs.license_to_display, rhs.license_to_display);
}

[[nodiscard]] bool same_public_plan(const EngineRemovePlan& lhs, const EngineRemovePlan& rhs) noexcept {
    return lhs.plan_token == rhs.plan_token && lhs.engine_id == rhs.engine_id &&
           lhs.installed_version == rhs.installed_version && lhs.install_path == rhs.install_path &&
           lhs.reclaimable_bytes == rhs.reclaimable_bytes;
}

[[nodiscard]] EngineManagerResult<std::uint64_t> default_available_space(const std::filesystem::path& requested) {
    std::error_code filesystem_error;
    auto cursor = std::filesystem::absolute(requested, filesystem_error);
    if (filesystem_error || cursor.empty()) {
        return error(EngineManagerErrorCode::io_error, "The engine installation location could not be resolved.");
    }
    while (!cursor.empty()) {
        const auto status = std::filesystem::status(cursor, filesystem_error);
        if (!filesystem_error && std::filesystem::exists(status)) {
            if (!std::filesystem::is_directory(status)) {
                return error(EngineManagerErrorCode::invalid_request,
                             "The engine installation root or its parent is not a directory.");
            }
            const auto space = std::filesystem::space(cursor, filesystem_error);
            if (filesystem_error) {
                return error(EngineManagerErrorCode::io_error, "Available disk space could not be determined.");
            }
            return space.available;
        }
        filesystem_error.clear();
        const auto parent = cursor.parent_path();
        if (parent == cursor) {
            break;
        }
        cursor = parent;
    }
    return error(EngineManagerErrorCode::io_error, "An existing disk location for the engine store was not found.");
}

[[nodiscard]] bool is_valid_installed_record(const InstalledEngineRecord& record,
                                             const std::filesystem::path& root,
                                             std::string& explanation) {
    if (!valid_metadata(record.metadata, explanation) || !record.metadata.version ||
        !valid_plain_text(*record.metadata.version, 128U) || record.installed_size_bytes == 0U ||
        !valid_sha256(record.verification.checksum)) {
        explanation = "The installed engine manifest is incomplete or invalid.";
        return false;
    }
    if (record.install_path.empty() || !path_is_within(root, record.install_path)) {
        explanation = "The installed engine path is outside the managed engine store.";
        return false;
    }
    std::error_code filesystem_error;
    const auto status = std::filesystem::symlink_status(record.install_path, filesystem_error);
    if (filesystem_error || std::filesystem::is_symlink(status) ||
        (!std::filesystem::is_directory(status) && !std::filesystem::is_regular_file(status))) {
        explanation = "The installed engine location is missing, unsafe, or not a managed file or directory.";
        return false;
    }
    explanation.clear();
    return true;
}

} // namespace

EngineManager::EngineManager(std::shared_ptr<EngineStore> store, EngineManagerOptions options)
    : store_(std::move(store)), options_(std::move(options)) {}

EngineManagerResult<bool> EngineManager::replace_catalog(std::vector<EngineMetadata> entries) {
    if (entries.size() > kMaximumCatalogEntries) {
        return error(EngineManagerErrorCode::invalid_request, "The engine catalog exceeds its entry limit.");
    }
    std::unordered_map<std::string, EngineMetadata> replacement;
    replacement.reserve(entries.size());
    for (auto& metadata : entries) {
        std::string explanation;
        if (!valid_metadata(metadata, explanation)) {
            return error(EngineManagerErrorCode::invalid_request, std::move(explanation));
        }
        if (!replacement.emplace(metadata.id, std::move(metadata)).second) {
            return error(EngineManagerErrorCode::invalid_request, "The engine catalog contains a duplicate identifier.");
        }
    }
    std::unique_lock operation_lock(mutation_mutex_);
    std::lock_guard state_lock(state_mutex_);
    catalog_ = std::move(replacement);
    pending_installs_.clear();
    pending_removals_.clear();
    return true;
}

EngineManagerResult<std::vector<InstalledEngineRecord>> EngineManager::installed_records() const {
    if (!store_) {
        return std::vector<InstalledEngineRecord>{};
    }
    auto result = store_->list_installed();
    if (const auto* failure = std::get_if<EngineManagerError>(&result)) {
        return *failure;
    }
    auto records = std::get<std::vector<InstalledEngineRecord>>(std::move(result));
    if (records.size() > kMaximumCatalogEntries) {
        return error(EngineManagerErrorCode::io_error, "The installed engine registry exceeds its entry limit.");
    }
    const auto root = store_->install_root();
    std::set<std::string> unique;
    for (const auto& record : records) {
        std::string explanation;
        if (!is_valid_installed_record(record, root, explanation) || !unique.insert(record.metadata.id).second) {
            return error(EngineManagerErrorCode::io_error, explanation.empty()
                                                                 ? "The installed engine registry contains duplicate identifiers."
                                                                 : std::move(explanation));
        }
    }
    return records;
}

EngineManagerResult<std::vector<EngineInventoryEntry>> EngineManager::list_engines() const {
    std::shared_lock operation_lock(mutation_mutex_);
    auto installed_result = installed_records();
    if (const auto* failure = std::get_if<EngineManagerError>(&installed_result)) {
        return *failure;
    }
    std::unordered_map<std::string, InstalledEngineRecord> installed;
    for (auto& record : std::get<std::vector<InstalledEngineRecord>>(std::move(installed_result))) {
        installed.emplace(record.metadata.id, std::move(record));
    }

    std::unordered_map<std::string, EngineMetadata> catalog;
    {
        std::lock_guard state_lock(state_mutex_);
        catalog = catalog_;
    }
    for (const auto& [id, record] : installed) {
        if (catalog.find(id) == catalog.end()) {
            catalog.emplace(id, record.metadata);
        }
    }

    std::vector<EngineInventoryEntry> inventory;
    inventory.reserve(catalog.size());
    const auto platform = current_platform();
    for (auto& [id, metadata] : catalog) {
        EngineInventoryEntry entry;
        entry.metadata = metadata;
        const auto installed_item = installed.find(id);
        if (installed_item != installed.end()) {
            const auto& record = installed_item->second;
            entry.installed_path = record.install_path;
            entry.actual_installed_size_bytes = record.installed_size_bytes;
            entry.installed_verification = record.verification;
            if (metadata.version && *metadata.version != *record.metadata.version) {
                entry.availability = EngineAvailability::update_available;
                entry.availability_explanation = "A different catalog release is available; installation requires an explicit plan.";
            } else if (!metadata.version) {
                entry.availability = EngineAvailability::installed_release_unlisted;
                entry.availability_explanation = "The installed release is present, but the catalog has no resolved version.";
            } else {
                entry.availability = EngineAvailability::installed;
                entry.availability_explanation = "This exact release is installed locally.";
            }
        } else {
            std::string incomplete;
            if (!complete_for_install(metadata, incomplete)) {
                entry.availability = EngineAvailability::catalog_metadata_incomplete;
                entry.availability_explanation = std::move(incomplete);
            } else if (!store_) {
                entry.availability = EngineAvailability::unavailable;
                entry.availability_explanation = "No local engine store is configured for explicit installation.";
            } else if (!platform) {
                entry.availability = EngineAvailability::unavailable;
                entry.availability_explanation = "The running platform could not be identified safely.";
            } else if (std::find(metadata.supported_platforms->begin(), metadata.supported_platforms->end(), *platform) ==
                       metadata.supported_platforms->end()) {
                entry.availability = EngineAvailability::unavailable;
                entry.availability_explanation = "The catalog does not list this release for the current platform.";
            } else {
                entry.availability = EngineAvailability::available;
                entry.availability_explanation = "A resolved local package may be installed after an explicit plan and confirmation.";
            }
        }
        inventory.push_back(std::move(entry));
    }
    std::sort(inventory.begin(), inventory.end(), [](const auto& lhs, const auto& rhs) {
        return lhs.metadata.id < rhs.metadata.id;
    });
    return inventory;
}

EngineManagerResult<EngineInstallPlan> EngineManager::plan_install(const EngineInstallRequest& request) {
    if (!store_) {
        return error(EngineManagerErrorCode::unavailable, "No engine store is configured for local installation.");
    }
    if (!is_ascii_identifier(request.engine_id) || request.local_artifact.empty()) {
        return error(EngineManagerErrorCode::invalid_request, "An engine identifier and explicit local package file are required.");
    }
    std::shared_lock operation_lock(mutation_mutex_);
    auto metadata_result = catalog_entry(request.engine_id);
    if (const auto* failure = std::get_if<EngineManagerError>(&metadata_result)) {
        return *failure;
    }
    const auto metadata = std::get<EngineMetadata>(std::move(metadata_result));
    std::string incomplete;
    if (!complete_for_install(metadata, incomplete)) {
        return error(EngineManagerErrorCode::unavailable, std::move(incomplete));
    }
    const auto current = current_platform();
    if (!current) {
        return error(EngineManagerErrorCode::unsupported, "The current operating system and architecture are not declared by this build.");
    }
    if (std::find(metadata.supported_platforms->begin(), metadata.supported_platforms->end(), *current) ==
        metadata.supported_platforms->end()) {
        return error(EngineManagerErrorCode::unsupported, "This engine release is not declared for the current platform.");
    }
    if (metadata.license && request.accepted_license_identifier != metadata.license->identifier) {
        return error(EngineManagerErrorCode::license_not_accepted,
                     "Review the displayed license and explicitly accept its exact catalog identifier before planning installation.");
    }
    if (!metadata.license) {
        return error(EngineManagerErrorCode::unavailable, "The catalog has not resolved the engine license; installation is disabled.");
    }

    auto installed_result = installed_records();
    if (const auto* failure = std::get_if<EngineManagerError>(&installed_result)) {
        return *failure;
    }
    const auto& installed = std::get<std::vector<InstalledEngineRecord>>(installed_result);
    for (const auto& dependency : *metadata.dependencies) {
        const auto found = std::find_if(installed.begin(), installed.end(), [&](const auto& record) {
            return record.metadata.id == dependency.engine_id;
        });
        if (found == installed.end()) {
            return error(EngineManagerErrorCode::unavailable,
                         "A required engine dependency is not installed. Install dependencies explicitly before this engine.");
        }
        if (dependency.exact_version && found->metadata.version != dependency.exact_version) {
            return error(EngineManagerErrorCode::unavailable,
                         "An installed engine dependency does not match the catalog's exact version requirement.");
        }
    }

    auto artifact_result = canonical_existing_file(request.local_artifact, "package");
    if (const auto* failure = std::get_if<EngineManagerError>(&artifact_result)) {
        return *failure;
    }
    const auto artifact = std::get<std::filesystem::path>(std::move(artifact_result));
    auto artifact_size_result = local_file_size(artifact);
    if (const auto* failure = std::get_if<EngineManagerError>(&artifact_size_result)) {
        return *failure;
    }
    const auto artifact_size = std::get<std::uint64_t>(artifact_size_result);
    if (metadata.package_size_bytes && artifact_size != *metadata.package_size_bytes) {
        return error(EngineManagerErrorCode::integrity_failure, "The local package size does not match the catalog metadata.");
    }
    auto digest_result = sha256_file(artifact);
    if (const auto* failure = std::get_if<EngineManagerError>(&digest_result)) {
        return *failure;
    }
    if (!digest_matches(std::get<std::string>(digest_result), metadata.checksum->hexadecimal_digest)) {
        return error(EngineManagerErrorCode::integrity_failure, "The local package SHA-256 does not match the catalog.");
    }

    EngineSignatureState signature_state = EngineSignatureState::not_provided;
    std::optional<std::filesystem::path> signature_path;
    std::optional<std::string> verified_signer;
    if (metadata.signature) {
        if (!request.local_detached_signature) {
            return error(EngineManagerErrorCode::signature_unavailable,
                         "This catalog release requires its detached signature file.");
        }
        auto canonical_signature = canonical_existing_file(*request.local_detached_signature, "signature");
        if (const auto* failure = std::get_if<EngineManagerError>(&canonical_signature)) {
            return *failure;
        }
        signature_path = std::get<std::filesystem::path>(std::move(canonical_signature));
        if (metadata.signature->signature_sha256) {
            auto signature_digest = sha256_file(*signature_path);
            if (const auto* failure = std::get_if<EngineManagerError>(&signature_digest)) {
                return *failure;
            }
            if (!digest_matches(std::get<std::string>(signature_digest), *metadata.signature->signature_sha256)) {
                return error(EngineManagerErrorCode::integrity_failure,
                             "The detached signature file does not match its catalog SHA-256.");
            }
        }
        if (!options_.signature_verifier) {
            return error(EngineManagerErrorCode::signature_unavailable,
                         "This release declares a signature, but no compatible trust verifier is configured.");
        }
        EngineManagerResult<EngineSignatureVerification> signature_result =
            error(EngineManagerErrorCode::internal_error, "The signature verifier did not return a result.");
        try {
            signature_result = options_.signature_verifier(artifact, *signature_path, *metadata.signature);
        } catch (...) {
            return error(EngineManagerErrorCode::internal_error, "The configured signature verifier failed safely.");
        }
        if (const auto* failure = std::get_if<EngineManagerError>(&signature_result)) {
            return *failure;
        }
        const auto verification = std::get<EngineSignatureVerification>(std::move(signature_result));
        if (!verification.verified || verification.signer != metadata.signature->expected_signer) {
            return error(EngineManagerErrorCode::integrity_failure,
                         "The detached package signature is invalid or belongs to an unexpected signer.");
        }
        signature_state = EngineSignatureState::verified;
        verified_signer = verification.signer;
    } else if (request.local_detached_signature) {
        return error(EngineManagerErrorCode::invalid_request,
                     "A signature file cannot be accepted unless the trusted catalog declares its expected signer.");
    }

    std::uint64_t required_space = *metadata.installed_size_bytes;
    const auto existing = std::find_if(installed.begin(), installed.end(), [&](const auto& record) {
        return record.metadata.id == metadata.id;
    });
    if (existing != installed.end()) {
        if (existing->installed_size_bytes > std::numeric_limits<std::uint64_t>::max() - required_space) {
            return error(EngineManagerErrorCode::invalid_request, "The update disk-space requirement overflows.");
        }
        required_space += existing->installed_size_bytes;
    }
    if (options_.free_space_reserve_bytes > std::numeric_limits<std::uint64_t>::max() - required_space) {
        return error(EngineManagerErrorCode::invalid_request, "The disk-space requirement overflows.");
    }
    required_space += options_.free_space_reserve_bytes;
    auto available_result = query_available_space(store_->install_root());
    if (const auto* failure = std::get_if<EngineManagerError>(&available_result)) {
        return *failure;
    }
    if (std::get<std::uint64_t>(available_result) < required_space) {
        return error(EngineManagerErrorCode::insufficient_disk_space,
                     "The engine store does not have enough free space for a safe transactional installation.");
    }

    std::lock_guard state_lock(state_mutex_);
    if (next_plan_token_ == 0U) {
        return error(EngineManagerErrorCode::conflict, "No additional unique engine plans can be created in this session.");
    }
    EngineInstallPlan plan;
    plan.plan_token = next_plan_token_++;
    plan.engine_id = metadata.id;
    plan.version = *metadata.version;
    plan.local_artifact = artifact;
    plan.local_detached_signature = signature_path;
    plan.artifact_size_bytes = artifact_size;
    plan.required_free_space_bytes = required_space;
    plan.checksum = *metadata.checksum;
    plan.signature_state = signature_state;
    plan.verified_signer = std::move(verified_signer);
    plan.license_to_display = metadata.license;
    pending_installs_.emplace(plan.plan_token, PendingInstall{plan, metadata});
    return plan;
}

EngineManagerResult<InstalledEngineRecord> EngineManager::execute_install(const EngineInstallPlan& requested_plan) {
    if (!store_) {
        return error(EngineManagerErrorCode::unavailable, "No engine store is configured for local installation.");
    }
    std::unique_lock operation_lock(mutation_mutex_);
    PendingInstall pending;
    {
        std::lock_guard state_lock(state_mutex_);
        const auto found = pending_installs_.find(requested_plan.plan_token);
        if (found == pending_installs_.end() || !same_public_plan(found->second.plan, requested_plan)) {
            return error(EngineManagerErrorCode::conflict, "The installation plan is unknown, altered, expired, or already used.");
        }
        pending = found->second;
        pending_installs_.erase(found);
    }
    auto metadata_result = catalog_entry(pending.plan.engine_id);
    if (const auto* failure = std::get_if<EngineManagerError>(&metadata_result)) {
        return *failure;
    }
    if (std::get<EngineMetadata>(metadata_result).version != pending.metadata.version ||
        !same_license(std::get<EngineMetadata>(metadata_result).license, pending.metadata.license)) {
        return error(EngineManagerErrorCode::conflict, "The engine catalog changed after the installation plan was created.");
    }
    auto digest_result = sha256_file(pending.plan.local_artifact);
    if (const auto* failure = std::get_if<EngineManagerError>(&digest_result)) {
        return *failure;
    }
    if (!digest_matches(std::get<std::string>(digest_result), pending.plan.checksum.hexadecimal_digest)) {
        return error(EngineManagerErrorCode::integrity_failure,
                     "The local package changed after planning and no installation was started.");
    }
    if (pending.plan.local_detached_signature && pending.metadata.signature && options_.signature_verifier) {
        auto canonical_signature = canonical_existing_file(*pending.plan.local_detached_signature, "signature");
        if (const auto* failure = std::get_if<EngineManagerError>(&canonical_signature)) {
            return *failure;
        }
        if (std::get<std::filesystem::path>(canonical_signature) != *pending.plan.local_detached_signature) {
            return error(EngineManagerErrorCode::integrity_failure,
                         "The detached signature path changed after planning.");
        }
        if (pending.metadata.signature->signature_sha256) {
            auto signature_digest = sha256_file(*pending.plan.local_detached_signature);
            if (const auto* failure = std::get_if<EngineManagerError>(&signature_digest)) {
                return *failure;
            }
            if (!digest_matches(std::get<std::string>(signature_digest),
                                *pending.metadata.signature->signature_sha256)) {
                return error(EngineManagerErrorCode::integrity_failure,
                             "The detached signature file changed after planning.");
            }
        }
        EngineManagerResult<EngineSignatureVerification> signature_result =
            error(EngineManagerErrorCode::internal_error, "The signature verifier did not return a result.");
        try {
            signature_result = options_.signature_verifier(pending.plan.local_artifact,
                                                           *pending.plan.local_detached_signature,
                                                           *pending.metadata.signature);
        } catch (...) {
            return error(EngineManagerErrorCode::internal_error, "The configured signature verifier failed safely.");
        }
        if (const auto* failure = std::get_if<EngineManagerError>(&signature_result)) {
            return *failure;
        }
        const auto verification = std::get<EngineSignatureVerification>(std::move(signature_result));
        if (!verification.verified || verification.signer != pending.metadata.signature->expected_signer ||
            pending.plan.signature_state != EngineSignatureState::verified ||
            pending.plan.verified_signer != verification.signer) {
            return error(EngineManagerErrorCode::integrity_failure,
                         "The package signature no longer verifies against the planned trust identity.");
        }
    } else if (pending.metadata.signature) {
        return error(EngineManagerErrorCode::signature_unavailable,
                     "The required signature verifier is no longer configured.");
    }
    auto available_result = query_available_space(store_->install_root());
    if (const auto* failure = std::get_if<EngineManagerError>(&available_result)) {
        return *failure;
    }
    if (std::get<std::uint64_t>(available_result) < pending.plan.required_free_space_bytes) {
        return error(EngineManagerErrorCode::insufficient_disk_space,
                     "Free space fell below the planned safe installation requirement.");
    }
    EngineManagerResult<InstalledEngineRecord> install_result =
        error(EngineManagerErrorCode::internal_error, "The engine store did not return an installation result.");
    try {
        install_result = store_->install(pending.plan, pending.metadata);
    } catch (...) {
        return error(EngineManagerErrorCode::internal_error, "The local engine store failed safely during installation.");
    }
    if (const auto* failure = std::get_if<EngineManagerError>(&install_result)) {
        return *failure;
    }
    auto installed = std::get<InstalledEngineRecord>(std::move(install_result));
    std::string explanation;
    if (installed.metadata.id != pending.metadata.id || installed.metadata.version != pending.metadata.version ||
        !is_valid_installed_record(installed, store_->install_root(), explanation)) {
        return error(EngineManagerErrorCode::io_error,
                     "The engine store returned an invalid installation manifest; the store must repair or roll back its transaction.");
    }
    if (installed.verification.checksum.algorithm != pending.plan.checksum.algorithm ||
        !digest_matches(installed.verification.checksum.hexadecimal_digest, pending.plan.checksum.hexadecimal_digest) ||
        installed.verification.signature_state != pending.plan.signature_state ||
        installed.verification.signer != pending.plan.verified_signer) {
        return error(EngineManagerErrorCode::integrity_failure,
                     "The engine store did not preserve the verified package integrity metadata.");
    }
    {
        std::lock_guard state_lock(state_mutex_);
        activations_.erase(pending.plan.engine_id);
    }
    return installed;
}

EngineManagerResult<EngineRemovePlan> EngineManager::plan_remove(std::string_view engine_id) {
    if (!store_ || !is_ascii_identifier(engine_id)) {
        return error(EngineManagerErrorCode::invalid_request, "A configured engine store and valid engine identifier are required.");
    }
    std::shared_lock operation_lock(mutation_mutex_);
    auto installed_result = installed_records();
    if (const auto* failure = std::get_if<EngineManagerError>(&installed_result)) {
        return *failure;
    }
    const auto& installed = std::get<std::vector<InstalledEngineRecord>>(installed_result);
    const auto selected = std::find_if(installed.begin(), installed.end(), [&](const auto& record) {
        return record.metadata.id == engine_id;
    });
    if (selected == installed.end()) {
        return error(EngineManagerErrorCode::not_found, "The selected engine is not installed.");
    }
    for (const auto& candidate : installed) {
        if (!candidate.metadata.dependencies) {
            return error(EngineManagerErrorCode::unavailable,
                         "Removal is disabled because an installed engine has unknown dependencies.");
        }
        const auto dependent = std::find_if(candidate.metadata.dependencies->begin(), candidate.metadata.dependencies->end(),
                                            [&](const auto& dependency) { return dependency.engine_id == engine_id; });
        if (dependent != candidate.metadata.dependencies->end()) {
            return error(EngineManagerErrorCode::conflict,
                         "Another installed engine depends on this engine; remove that dependent explicitly first.");
        }
    }
    {
        std::lock_guard state_lock(state_mutex_);
        const auto active = activations_.find(std::string(engine_id));
        if (active != activations_.end() && !active->second->handle.expired()) {
            return error(EngineManagerErrorCode::conflict,
                         "This engine is in use. Release all activation leases before planning removal.");
        }
    }
    std::lock_guard state_lock(state_mutex_);
    if (next_plan_token_ == 0U) {
        return error(EngineManagerErrorCode::conflict, "No additional unique engine plans can be created in this session.");
    }
    EngineRemovePlan plan;
    plan.plan_token = next_plan_token_++;
    plan.engine_id = selected->metadata.id;
    plan.installed_version = *selected->metadata.version;
    plan.install_path = selected->install_path;
    plan.reclaimable_bytes = selected->installed_size_bytes;
    pending_removals_.emplace(plan.plan_token, PendingRemove{plan});
    return plan;
}

EngineManagerResult<bool> EngineManager::execute_remove(const EngineRemovePlan& requested_plan) {
    if (!store_) {
        return error(EngineManagerErrorCode::unavailable, "No engine store is configured for removal.");
    }
    std::unique_lock operation_lock(mutation_mutex_);
    PendingRemove pending;
    {
        std::lock_guard state_lock(state_mutex_);
        const auto found = pending_removals_.find(requested_plan.plan_token);
        if (found == pending_removals_.end() || !same_public_plan(found->second.plan, requested_plan)) {
            return error(EngineManagerErrorCode::conflict, "The removal plan is unknown, altered, expired, or already used.");
        }
        pending = found->second;
        pending_removals_.erase(found);
        const auto active = activations_.find(pending.plan.engine_id);
        if (active != activations_.end() && !active->second->handle.expired()) {
            return error(EngineManagerErrorCode::conflict, "This engine became active after planning and cannot be removed yet.");
        }
    }
    auto installed_result = installed_records();
    if (const auto* failure = std::get_if<EngineManagerError>(&installed_result)) {
        return *failure;
    }
    const auto& installed = std::get<std::vector<InstalledEngineRecord>>(installed_result);
    const auto still_installed = std::find_if(installed.begin(), installed.end(), [&](const auto& record) {
        return record.metadata.id == pending.plan.engine_id && record.metadata.version == pending.plan.installed_version &&
               record.install_path == pending.plan.install_path;
    });
    if (still_installed == installed.end()) {
        return error(EngineManagerErrorCode::conflict, "The selected installation changed after the removal plan was created.");
    }
    for (const auto& candidate : installed) {
        if (!candidate.metadata.dependencies) {
            return error(EngineManagerErrorCode::unavailable,
                         "Removal is disabled because an installed engine has unknown dependencies.");
        }
        if (candidate.metadata.id != pending.plan.engine_id &&
            std::any_of(candidate.metadata.dependencies->begin(), candidate.metadata.dependencies->end(),
                        [&](const auto& dependency) { return dependency.engine_id == pending.plan.engine_id; })) {
            return error(EngineManagerErrorCode::conflict,
                         "Another installed engine depends on this engine; remove that dependent explicitly first.");
        }
    }
    EngineManagerResult<bool> removal_result =
        error(EngineManagerErrorCode::internal_error, "The engine store did not return a removal result.");
    try {
        removal_result = store_->remove(pending.plan);
    } catch (...) {
        return error(EngineManagerErrorCode::internal_error, "The local engine store failed safely during removal.");
    }
    if (const auto* failure = std::get_if<EngineManagerError>(&removal_result)) {
        return *failure;
    }
    if (!std::get<bool>(removal_result)) {
        return error(EngineManagerErrorCode::io_error, "The engine store could not complete independent removal.");
    }
    {
        std::lock_guard state_lock(state_mutex_);
        activations_.erase(pending.plan.engine_id);
    }
    return true;
}

EngineManagerResult<EngineActivation> EngineManager::activate(std::string_view engine_id) {
    if (!store_ || !is_ascii_identifier(engine_id)) {
        return error(EngineManagerErrorCode::invalid_request, "A configured engine store and valid engine identifier are required.");
    }
    std::shared_lock operation_lock(mutation_mutex_);
    auto installed_result = installed_records();
    if (const auto* failure = std::get_if<EngineManagerError>(&installed_result)) {
        return *failure;
    }
    auto records = std::get<std::vector<InstalledEngineRecord>>(std::move(installed_result));
    const auto selected = std::find_if(records.begin(), records.end(), [&](const auto& record) {
        return record.metadata.id == engine_id;
    });
    if (selected == records.end()) {
        return error(EngineManagerErrorCode::not_found, "The selected engine is not installed.");
    }
    return activate_installed(*selected);
}

EngineManagerResult<EngineActivation> EngineManager::activate_installed(const InstalledEngineRecord& installed) {
    std::shared_ptr<ActivationState> activation_state;
    {
        std::unique_lock state_lock(state_mutex_);
        auto& state = activations_[installed.metadata.id];
        if (!state) {
            state = std::make_shared<ActivationState>();
        }
        activation_state = state;
        while (activation_state->loading) {
            activation_state->ready.wait(state_lock);
            if (auto handle = activation_state->handle.lock()) {
                return EngineActivation{installed.metadata.id, *installed.metadata.version, std::move(handle)};
            }
        }
        if (auto handle = activation_state->handle.lock()) {
            return EngineActivation{installed.metadata.id, *installed.metadata.version, std::move(handle)};
        }
        activation_state->loading = true;
    }
    EngineManagerResult<std::shared_ptr<void>> activation_result =
        error(EngineManagerErrorCode::internal_error, "The engine store did not return an activation result.");
    try {
        activation_result = store_->activate(installed);
    } catch (...) {
        activation_result = error(EngineManagerErrorCode::internal_error, "The local engine activation adapter failed safely.");
    }
    std::unique_lock state_lock(state_mutex_);
    activation_state->loading = false;
    if (const auto* failure = std::get_if<EngineManagerError>(&activation_result)) {
        activation_state->ready.notify_all();
        return *failure;
    }
    auto handle = std::get<std::shared_ptr<void>>(std::move(activation_result));
    if (!handle) {
        activation_state->ready.notify_all();
        return error(EngineManagerErrorCode::internal_error, "The local engine adapter returned an empty activation handle.");
    }
    activation_state->handle = handle;
    activation_state->ready.notify_all();
    return EngineActivation{installed.metadata.id, *installed.metadata.version, std::move(handle)};
}

EngineManagerResult<EngineActivation> EngineManager::activate_capability(
    EngineKind kind, std::string_view exact_capability) {
    if (!is_valid_engine_kind(kind) || exact_capability.empty() || exact_capability.size() > 256U ||
        exact_capability.find('\0') != std::string_view::npos) {
        return error(EngineManagerErrorCode::invalid_request,
                     "A valid engine kind and exact bounded capability identifier are required.");
    }
    if (!store_) {
        return error(EngineManagerErrorCode::unavailable,
                     "No local engine store is configured for capability routing.");
    }

    std::shared_lock operation_lock(mutation_mutex_);
    auto installed_result = installed_records();
    if (const auto* failure = std::get_if<EngineManagerError>(&installed_result)) {
        return *failure;
    }
    const auto& records = std::get<std::vector<InstalledEngineRecord>>(installed_result);
    const InstalledEngineRecord* selected = nullptr;
    for (const auto& record : records) {
        if (record.metadata.kind != kind || !record.metadata.capabilities ||
            std::find(record.metadata.capabilities->begin(), record.metadata.capabilities->end(),
                      exact_capability) == record.metadata.capabilities->end()) {
            continue;
        }
        if (selected != nullptr) {
            return error(EngineManagerErrorCode::conflict,
                         "More than one installed engine provides this exact capability and kind.");
        }
        selected = &record;
    }
    if (selected == nullptr) {
        return error(EngineManagerErrorCode::unavailable,
                     "No installed engine provides this exact capability and kind.");
    }
    return activate_installed(*selected);
}

EngineManagerResult<EngineMetadata> EngineManager::catalog_entry(std::string_view engine_id) const {
    std::lock_guard state_lock(state_mutex_);
    const auto found = catalog_.find(std::string(engine_id));
    if (found == catalog_.end()) {
        return error(EngineManagerErrorCode::not_found, "The selected engine release is not present in the local catalog.");
    }
    return found->second;
}

EngineManagerResult<std::uint64_t> EngineManager::query_available_space(const std::filesystem::path& path) const {
    if (options_.available_space) {
        try {
            return options_.available_space(path);
        } catch (...) {
            return error(EngineManagerErrorCode::io_error, "The configured disk-space provider failed safely.");
        }
    }
    return default_available_space(path);
}

std::optional<EnginePlatform> EngineManager::current_platform() noexcept {
#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
    return EnginePlatform::windows_x64;
#elif defined(_WIN32) && (defined(_M_ARM64) || defined(__aarch64__))
    return EnginePlatform::windows_arm64;
#elif defined(__APPLE__) && (defined(__x86_64__) || defined(_M_X64))
    return EnginePlatform::macos_x64;
#elif defined(__APPLE__) && (defined(__aarch64__) || defined(__arm64__))
    return EnginePlatform::macos_arm64;
#elif defined(__linux__) && (defined(__x86_64__) || defined(_M_X64))
    return EnginePlatform::linux_x64;
#elif defined(__linux__) && (defined(__aarch64__) || defined(_M_ARM64))
    return EnginePlatform::linux_arm64;
#else
    return std::nullopt;
#endif
}

std::string_view to_string(EngineKind value) noexcept {
    switch (value) {
    case EngineKind::tesseract: return "tesseract";
    case EngineKind::ocr_language_pack: return "ocr_language_pack";
    case EngineKind::ffmpeg: return "ffmpeg";
    case EngineKind::whisper_cpp: return "whisper_cpp";
    case EngineKind::opencv_extensions: return "opencv_extensions";
    case EngineKind::onnx_runtime: return "onnx_runtime";
    case EngineKind::local_ai_model: return "local_ai_model";
    case EngineKind::other: return "other";
    }
    return "unknown";
}

std::string_view to_string(EnginePlatform value) noexcept {
    switch (value) {
    case EnginePlatform::windows_x64: return "windows_x64";
    case EnginePlatform::windows_arm64: return "windows_arm64";
    case EnginePlatform::macos_x64: return "macos_x64";
    case EnginePlatform::macos_arm64: return "macos_arm64";
    case EnginePlatform::linux_x64: return "linux_x64";
    case EnginePlatform::linux_arm64: return "linux_arm64";
    }
    return "unknown";
}

std::string_view to_string(EngineAvailability value) noexcept {
    switch (value) {
    case EngineAvailability::installed: return "installed";
    case EngineAvailability::update_available: return "update_available";
    case EngineAvailability::available: return "available";
    case EngineAvailability::catalog_metadata_incomplete: return "catalog_metadata_incomplete";
    case EngineAvailability::installed_release_unlisted: return "installed_release_unlisted";
    case EngineAvailability::unavailable: return "unavailable";
    }
    return "unknown";
}

std::string_view to_string(EngineSignatureState value) noexcept {
    switch (value) {
    case EngineSignatureState::not_provided: return "not_provided";
    case EngineSignatureState::verified: return "verified";
    case EngineSignatureState::verification_unavailable: return "verification_unavailable";
    case EngineSignatureState::invalid: return "invalid";
    }
    return "unknown";
}

std::string_view to_string(EngineManagerErrorCode value) noexcept {
    switch (value) {
    case EngineManagerErrorCode::invalid_request: return "invalid_request";
    case EngineManagerErrorCode::not_found: return "not_found";
    case EngineManagerErrorCode::unavailable: return "unavailable";
    case EngineManagerErrorCode::unsupported: return "unsupported";
    case EngineManagerErrorCode::insufficient_disk_space: return "insufficient_disk_space";
    case EngineManagerErrorCode::license_not_accepted: return "license_not_accepted";
    case EngineManagerErrorCode::integrity_failure: return "integrity_failure";
    case EngineManagerErrorCode::signature_unavailable: return "signature_unavailable";
    case EngineManagerErrorCode::conflict: return "conflict";
    case EngineManagerErrorCode::io_error: return "io_error";
    case EngineManagerErrorCode::permission_denied: return "permission_denied";
    case EngineManagerErrorCode::internal_error: return "internal_error";
    }
    return "unknown";
}

} // namespace nudglet::engines
