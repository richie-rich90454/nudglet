// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/engines/engine_manager.h"

#include <catch2/catch_test_macros.hpp>

#include <openssl/evp.h>

#include <atomic>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::engines;

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{};
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-engine-manager-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(sequence.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

[[nodiscard]] std::string sha256(std::string_view bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int count = 0U;
    REQUIRE(EVP_Digest(bytes.data(), bytes.size(), digest.data(), &count, EVP_sha256(), nullptr) == 1);
    REQUIRE(count == 32U);
    constexpr char digits[] = "0123456789abcdef";
    std::string result(64U, '\0');
    for (std::size_t index = 0U; index < 32U; ++index) {
        result[index * 2U] = digits[digest[index] >> 4U];
        result[index * 2U + 1U] = digits[digest[index] & 0x0fU];
    }
    return result;
}

void write_file(const std::filesystem::path& path, std::string_view contents) {
    std::filesystem::create_directories(path.parent_path());
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    REQUIRE(output.good());
}

[[nodiscard]] bool failed_with(const auto& result, EngineManagerErrorCode code) {
    return std::holds_alternative<EngineManagerError>(result) &&
           std::get<EngineManagerError>(result).code == code;
}

class MemoryEngineStore final : public EngineStore {
  public:
    explicit MemoryEngineStore(std::filesystem::path root) : root_(std::move(root)) {
        std::filesystem::create_directories(root_);
    }

    [[nodiscard]] std::filesystem::path install_root() const override { return root_; }

    [[nodiscard]] EngineManagerResult<std::vector<InstalledEngineRecord>> list_installed() const override {
        return installed_;
    }

    [[nodiscard]] EngineManagerResult<InstalledEngineRecord>
    install(const EngineInstallPlan& plan, const EngineMetadata& metadata) override {
        ++install_calls;
        const auto target = root_ / metadata.id / plan.version;
        std::error_code ignored;
        std::filesystem::remove_all(root_ / metadata.id, ignored);
        std::filesystem::create_directories(target);
        std::filesystem::copy_file(plan.local_artifact, target / "package.bin",
                                  std::filesystem::copy_options::overwrite_existing);
        InstalledEngineRecord record{
            .metadata = metadata,
            .install_path = target,
            .installed_size_bytes = *metadata.installed_size_bytes,
            .verification = EngineVerificationRecord{
                .checksum = plan.checksum,
                .signature_state = plan.signature_state,
                .signer = plan.verified_signer}};
        std::erase_if(installed_, [&](const auto& current) { return current.metadata.id == metadata.id; });
        installed_.push_back(record);
        return record;
    }

    [[nodiscard]] EngineManagerResult<bool> remove(const EngineRemovePlan& plan) override {
        ++remove_calls;
        std::error_code filesystem_error;
        std::filesystem::remove_all(plan.install_path, filesystem_error);
        if (filesystem_error) {
            return EngineManagerError{EngineManagerErrorCode::io_error, "fixture removal failed"};
        }
        std::erase_if(installed_, [&](const auto& record) { return record.metadata.id == plan.engine_id; });
        return true;
    }

    [[nodiscard]] EngineManagerResult<std::shared_ptr<void>>
    activate(const InstalledEngineRecord&) override {
        ++activate_calls;
        return std::static_pointer_cast<void>(std::make_shared<int>(42));
    }

    std::vector<InstalledEngineRecord> installed_;
    unsigned install_calls{};
    unsigned remove_calls{};
    unsigned activate_calls{};

  private:
    std::filesystem::path root_;
};

[[nodiscard]] EngineManagerOptions deterministic_options(std::uint64_t free_space = 1ULL << 40U) {
    EngineManagerOptions options;
    options.free_space_reserve_bytes = 40U;
    options.available_space = [free_space](const std::filesystem::path&) -> EngineManagerResult<std::uint64_t> {
        return free_space;
    };
    return options;
}

[[nodiscard]] EngineMetadata resolved_metadata(std::string_view artifact_bytes, std::string id = "test-engine") {
    EngineMetadata metadata;
    metadata.id = std::move(id);
    metadata.kind = EngineKind::other;
    metadata.display_name = "Test engine";
    metadata.description = "Synthetic metadata for local manager behavior tests.";
    metadata.version = "1.2.3-fixture";
    metadata.package_size_bytes = artifact_bytes.size();
    metadata.installed_size_bytes = 100U;
    metadata.license = EngineLicense{
        .identifier = "fixture-license-id",
        .display_name = "Synthetic test license",
        .full_text = std::string("Terms supplied only by this test fixture."),
        .information_url = std::nullopt};
    metadata.dependencies = std::vector<EngineDependency>{};
    const auto platform = EngineManager::current_platform();
    metadata.supported_platforms = platform ? std::vector<EnginePlatform>{*platform}
                                            : std::vector<EnginePlatform>{};
    metadata.capabilities = std::vector<std::string>{"fixture-capability"};
    metadata.checksum = EngineChecksum{"sha256", sha256(artifact_bytes)};
    return metadata;
}

[[nodiscard]] std::shared_ptr<MemoryEngineStore> make_store(const TemporaryDirectory& temporary) {
    return std::make_shared<MemoryEngineStore>(temporary.path() / "managed-engines");
}

void add_installed_engine(const std::shared_ptr<MemoryEngineStore>& store, EngineMetadata metadata) {
    const auto install_path = store->install_root() / metadata.id / *metadata.version;
    std::filesystem::create_directories(install_path);
    const auto installed_size = *metadata.installed_size_bytes;
    const auto checksum = *metadata.checksum;
    store->installed_.push_back(InstalledEngineRecord{
        .metadata = std::move(metadata),
        .install_path = install_path,
        .installed_size_bytes = installed_size,
        .verification = EngineVerificationRecord{checksum, EngineSignatureState::not_provided, std::nullopt}});
}

TEST_CASE("Engine catalog preserves unresolved fields and does not invent releases or licenses") {
    TemporaryDirectory temporary;
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());
    EngineMetadata partial;
    partial.id = "whisper-cpp";
    partial.kind = EngineKind::whisper_cpp;
    partial.display_name = "Whisper.cpp";
    partial.dependencies = std::nullopt;
    REQUIRE(std::get<bool>(manager.replace_catalog({partial})));

    const auto inventory_result = manager.list_engines();
    REQUIRE(std::holds_alternative<std::vector<EngineInventoryEntry>>(inventory_result));
    const auto& inventory = std::get<std::vector<EngineInventoryEntry>>(inventory_result);
    REQUIRE(inventory.size() == 1U);
    CHECK(inventory[0].availability == EngineAvailability::catalog_metadata_incomplete);
    CHECK_FALSE(inventory[0].metadata.version.has_value());
    CHECK_FALSE(inventory[0].metadata.license.has_value());
    CHECK_FALSE(inventory[0].metadata.installed_size_bytes.has_value());

    const auto install = manager.plan_install({.engine_id = "whisper-cpp",
                                               .local_artifact = temporary.path() / "missing.bin"});
    CHECK(failed_with(install, EngineManagerErrorCode::unavailable));
    CHECK(store->install_calls == 0U);
}

TEST_CASE("An installation is only executed after a complete explicit plan and license acknowledgement") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "local package bytes";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    write_file(artifact, package);
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());
    auto metadata = resolved_metadata(package);
    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));

    const auto missing_acceptance = manager.plan_install({.engine_id = metadata.id, .local_artifact = artifact});
    CHECK(failed_with(missing_acceptance, EngineManagerErrorCode::license_not_accepted));
    CHECK(store->install_calls == 0U);

    const auto plan_result = manager.plan_install({.engine_id = metadata.id,
                                                   .local_artifact = artifact,
                                                   .accepted_license_identifier = metadata.license->identifier});
    REQUIRE(std::holds_alternative<EngineInstallPlan>(plan_result));
    const auto plan = std::get<EngineInstallPlan>(plan_result);
    CHECK(plan.artifact_size_bytes == package.size());
    CHECK(plan.required_free_space_bytes == 140U);
    CHECK(plan.signature_state == EngineSignatureState::not_provided);
    CHECK(store->install_calls == 0U);

    const auto installed_result = manager.execute_install(plan);
    REQUIRE(std::holds_alternative<InstalledEngineRecord>(installed_result));
    CHECK(store->install_calls == 1U);
    CHECK(std::get<InstalledEngineRecord>(installed_result).metadata.id == metadata.id);

    const auto inventory_result = manager.list_engines();
    REQUIRE(std::holds_alternative<std::vector<EngineInventoryEntry>>(inventory_result));
    REQUIRE(std::get<std::vector<EngineInventoryEntry>>(inventory_result).size() == 1U);
    CHECK(std::get<std::vector<EngineInventoryEntry>>(inventory_result)[0].availability == EngineAvailability::installed);
}

TEST_CASE("The package digest is checked before installation and again after the plan is made") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "original package";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    write_file(artifact, package);
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());
    auto metadata = resolved_metadata(package);
    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));

    auto mismatch = metadata;
    mismatch.checksum->hexadecimal_digest = sha256("different package");
    REQUIRE(std::get<bool>(manager.replace_catalog({mismatch})));
    const auto wrong_package = manager.plan_install({.engine_id = metadata.id,
                                                     .local_artifact = artifact,
                                                     .accepted_license_identifier = metadata.license->identifier});
    CHECK(failed_with(wrong_package, EngineManagerErrorCode::integrity_failure));
    CHECK(store->install_calls == 0U);

    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));
    const auto plan_result = manager.plan_install({.engine_id = metadata.id,
                                                   .local_artifact = artifact,
                                                   .accepted_license_identifier = metadata.license->identifier});
    REQUIRE(std::holds_alternative<EngineInstallPlan>(plan_result));
    write_file(artifact, "changed after preflight");
    const auto execution = manager.execute_install(std::get<EngineInstallPlan>(plan_result));
    CHECK(failed_with(execution, EngineManagerErrorCode::integrity_failure));
    CHECK(store->install_calls == 0U);
}

TEST_CASE("A signed release requires detached material and a verifier pinned to the expected signer") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "signed local package";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    const auto signature = temporary.path() / "package.sig";
    write_file(artifact, package);
    write_file(signature, "signature fixture");
    auto store = make_store(temporary);
    auto metadata = resolved_metadata(package);
    metadata.signature = EngineSignatureMetadata{
        .format = "test-detached",
        .expected_signer = "trusted-fixture-key",
        .expected_key_id = std::string("fixture-key-id"),
        .signature_sha256 = sha256("signature fixture")};
    EngineManager no_verifier(store, deterministic_options());
    REQUIRE(std::get<bool>(no_verifier.replace_catalog({metadata})));
    const auto unavailable = no_verifier.plan_install({.engine_id = metadata.id,
                                                       .local_artifact = artifact,
                                                       .local_detached_signature = signature,
                                                       .accepted_license_identifier = metadata.license->identifier});
    CHECK(failed_with(unavailable, EngineManagerErrorCode::signature_unavailable));
    CHECK(store->install_calls == 0U);

    auto options = deterministic_options();
    unsigned verification_calls = 0U;
    options.signature_verifier = [&verification_calls](const std::filesystem::path&,
                                                       const std::filesystem::path&,
                                                       const EngineSignatureMetadata& pinned)
        -> EngineManagerResult<EngineSignatureVerification> {
        ++verification_calls;
        return EngineSignatureVerification{true, pinned.expected_signer, "fixture verifier established trust"};
    };
    EngineManager verified_manager(store, std::move(options));
    REQUIRE(std::get<bool>(verified_manager.replace_catalog({metadata})));
    const auto plan_result = verified_manager.plan_install({.engine_id = metadata.id,
                                                            .local_artifact = artifact,
                                                            .local_detached_signature = signature,
                                                            .accepted_license_identifier = metadata.license->identifier});
    REQUIRE(std::holds_alternative<EngineInstallPlan>(plan_result));
    CHECK(std::get<EngineInstallPlan>(plan_result).signature_state == EngineSignatureState::verified);
    const auto installed = verified_manager.execute_install(std::get<EngineInstallPlan>(plan_result));
    REQUIRE(std::holds_alternative<InstalledEngineRecord>(installed));
    CHECK(verification_calls == 2U);
    CHECK(std::get<InstalledEngineRecord>(installed).verification.signature_state == EngineSignatureState::verified);
}

TEST_CASE("Disk-space preflight accounts for the new install and safety reserve") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "disk constrained package";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    write_file(artifact, package);
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options(139U));
    const auto metadata = resolved_metadata(package);
    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));
    const auto plan = manager.plan_install({.engine_id = metadata.id,
                                            .local_artifact = artifact,
                                            .accepted_license_identifier = metadata.license->identifier});
    CHECK(failed_with(plan, EngineManagerErrorCode::insufficient_disk_space));
    CHECK(store->install_calls == 0U);
}

TEST_CASE("Dependencies must be installed explicitly and removal does not cascade") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "dependent package";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    write_file(artifact, package);
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());
    auto dependent = resolved_metadata(package, "dependent-engine");
    dependent.dependencies = std::vector<EngineDependency>{{"base-engine", "4.0"}};
    REQUIRE(std::get<bool>(manager.replace_catalog({dependent})));
    const auto plan = manager.plan_install({.engine_id = dependent.id,
                                            .local_artifact = artifact,
                                            .accepted_license_identifier = dependent.license->identifier});
    CHECK(failed_with(plan, EngineManagerErrorCode::unavailable));
    CHECK(store->install_calls == 0U);

    auto base_metadata = resolved_metadata("base package", "base-engine");
    const auto base_path = store->install_root() / base_metadata.id / *base_metadata.version;
    std::filesystem::create_directories(base_path);
    store->installed_.push_back(InstalledEngineRecord{
        .metadata = base_metadata,
        .install_path = base_path,
        .installed_size_bytes = *base_metadata.installed_size_bytes,
        .verification = EngineVerificationRecord{*base_metadata.checksum, EngineSignatureState::not_provided, std::nullopt}});
    auto dependent_installed = dependent;
    dependent_installed.version = "0.9";
    dependent_installed.dependencies = std::vector<EngineDependency>{{"base-engine", "4.0"}};
    const auto dependent_path = store->install_root() / dependent.id / *dependent_installed.version;
    std::filesystem::create_directories(dependent_path);
    store->installed_.push_back(InstalledEngineRecord{
        .metadata = dependent_installed,
        .install_path = dependent_path,
        .installed_size_bytes = *dependent_installed.installed_size_bytes,
        .verification = EngineVerificationRecord{*dependent.checksum, EngineSignatureState::not_provided, std::nullopt}});

    const auto removal = manager.plan_remove("base-engine");
    CHECK(failed_with(removal, EngineManagerErrorCode::conflict));
    CHECK(store->remove_calls == 0U);
}

TEST_CASE("Engine loading is lazy, shared, and blocks removal while a lease remains active") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "lazy engine package";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    write_file(artifact, package);
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());
    const auto metadata = resolved_metadata(package);
    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));
    CHECK(store->activate_calls == 0U);
    const auto install_plan = manager.plan_install({.engine_id = metadata.id,
                                                    .local_artifact = artifact,
                                                    .accepted_license_identifier = metadata.license->identifier});
    REQUIRE(std::holds_alternative<EngineInstallPlan>(install_plan));
    REQUIRE(std::holds_alternative<InstalledEngineRecord>(manager.execute_install(std::get<EngineInstallPlan>(install_plan))));
    CHECK(store->activate_calls == 0U);

    auto first_result = manager.activate(metadata.id);
    REQUIRE(std::holds_alternative<EngineActivation>(first_result));
    auto second_result = manager.activate(metadata.id);
    REQUIRE(std::holds_alternative<EngineActivation>(second_result));
    auto first = std::get<EngineActivation>(std::move(first_result));
    auto second = std::get<EngineActivation>(std::move(second_result));
    CHECK(store->activate_calls == 1U);
    CHECK(first.handle == second.handle);
    CHECK(*first.as<int>() == 42);

    const auto blocked_removal = manager.plan_remove(metadata.id);
    CHECK(failed_with(blocked_removal, EngineManagerErrorCode::conflict));
    first.handle.reset();
    second.handle.reset();
    const auto removal_plan = manager.plan_remove(metadata.id);
    REQUIRE(std::holds_alternative<EngineRemovePlan>(removal_plan));
    CHECK(std::get<EngineRemovePlan>(removal_plan).reclaimable_bytes == 100U);
    REQUIRE(std::get<bool>(manager.execute_remove(std::get<EngineRemovePlan>(removal_plan))));
    CHECK(store->remove_calls == 1U);
    CHECK(failed_with(manager.activate(metadata.id), EngineManagerErrorCode::not_found));
}

TEST_CASE("Capability routing reports unavailable when no installed engine matches exactly") {
    TemporaryDirectory temporary;
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());

    const auto result = manager.activate_capability(EngineKind::tesseract, "ocr.text.v1");

    CHECK(failed_with(result, EngineManagerErrorCode::unavailable));
    CHECK(store->activate_calls == 0U);
}

TEST_CASE("Capability routing activates the unique exact installed kind and capability match") {
    TemporaryDirectory temporary;
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());

    auto matching = resolved_metadata("tesseract package", "tesseract-engine");
    matching.kind = EngineKind::tesseract;
    matching.capabilities = std::vector<std::string>{"ocr.text.v1"};
    add_installed_engine(store, std::move(matching));

    auto wrong_kind = resolved_metadata("ffmpeg package", "ffmpeg-engine");
    wrong_kind.kind = EngineKind::ffmpeg;
    wrong_kind.capabilities = std::vector<std::string>{"ocr.text.v1"};
    add_installed_engine(store, std::move(wrong_kind));

    const auto inventory = manager.list_engines();
    REQUIRE(std::holds_alternative<std::vector<EngineInventoryEntry>>(inventory));
    CHECK(store->activate_calls == 0U);

    const auto result = manager.activate_capability(EngineKind::tesseract, "ocr.text.v1");

    REQUIRE(std::holds_alternative<EngineActivation>(result));
    CHECK(std::get<EngineActivation>(result).engine_id == "tesseract-engine");
    CHECK(store->activate_calls == 1U);
}

TEST_CASE("Capability routing refuses ambiguous installed providers without activating either") {
    TemporaryDirectory temporary;
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());

    auto first = resolved_metadata("first OCR package", "first-ocr-engine");
    first.kind = EngineKind::tesseract;
    first.capabilities = std::vector<std::string>{"ocr.text.v1"};
    add_installed_engine(store, std::move(first));
    auto second = resolved_metadata("second OCR package", "second-ocr-engine");
    second.kind = EngineKind::tesseract;
    second.capabilities = std::vector<std::string>{"ocr.text.v1"};
    add_installed_engine(store, std::move(second));

    const auto result = manager.activate_capability(EngineKind::tesseract, "ocr.text.v1");

    CHECK(failed_with(result, EngineManagerErrorCode::conflict));
    CHECK(store->activate_calls == 0U);
}

TEST_CASE("Capability routing shares activation leases and prevents removal until release") {
    TemporaryDirectory temporary;
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());

    auto metadata = resolved_metadata("leased OCR package", "leased-ocr-engine");
    metadata.kind = EngineKind::tesseract;
    metadata.capabilities = std::vector<std::string>{"ocr.text.v1"};
    add_installed_engine(store, std::move(metadata));

    auto first_result = manager.activate_capability(EngineKind::tesseract, "ocr.text.v1");
    REQUIRE(std::holds_alternative<EngineActivation>(first_result));
    auto second_result = manager.activate_capability(EngineKind::tesseract, "ocr.text.v1");
    REQUIRE(std::holds_alternative<EngineActivation>(second_result));
    auto first = std::get<EngineActivation>(std::move(first_result));
    auto second = std::get<EngineActivation>(std::move(second_result));

    CHECK(first.handle == second.handle);
    CHECK(store->activate_calls == 1U);
    CHECK(failed_with(manager.plan_remove("leased-ocr-engine"), EngineManagerErrorCode::conflict));
    first.handle.reset();
    second.handle.reset();
    CHECK(std::holds_alternative<EngineRemovePlan>(manager.plan_remove("leased-ocr-engine")));
}

TEST_CASE("Replacing the catalog invalidates pending install plans") {
    if (!EngineManager::current_platform()) {
        SUCCEED("No declared build platform is available for this environment.");
        return;
    }
    constexpr std::string_view package = "catalog revision package";
    TemporaryDirectory temporary;
    const auto artifact = temporary.path() / "package.bin";
    write_file(artifact, package);
    auto store = make_store(temporary);
    EngineManager manager(store, deterministic_options());
    auto metadata = resolved_metadata(package);
    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));
    const auto plan_result = manager.plan_install({.engine_id = metadata.id,
                                                   .local_artifact = artifact,
                                                   .accepted_license_identifier = metadata.license->identifier});
    REQUIRE(std::holds_alternative<EngineInstallPlan>(plan_result));
    REQUIRE(std::get<bool>(manager.replace_catalog({metadata})));
    CHECK(failed_with(manager.execute_install(std::get<EngineInstallPlan>(plan_result)), EngineManagerErrorCode::conflict));
    CHECK(store->install_calls == 0U);
}

} // namespace
