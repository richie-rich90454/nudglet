// SPDX-License-Identifier: GPL-3.0-only
#include "archive_inspector_fixture.h"
#include "nudglet/engines/local_archive_engine_store.h"

#include <catch2/catch_test_macros.hpp>
#include <openssl/evp.h>

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using namespace nudglet::engines;

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic_uint64_t next{};
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-local-engine-store-" +
                 std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
                 std::to_string(next.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }
    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::permissions(path_, std::filesystem::perms::owner_all,
                                     std::filesystem::perm_options::add, ignored);
        std::filesystem::remove_all(path_, ignored);
    }
    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

[[nodiscard]] std::string sha256(std::span<const std::byte> bytes) {
    std::array<unsigned char, EVP_MAX_MD_SIZE> digest{};
    unsigned int written = 0U;
    REQUIRE(EVP_Digest(bytes.data(), bytes.size(), digest.data(), &written, EVP_sha256(), nullptr) == 1);
    REQUIRE(written == 32U);
    constexpr char digits[] = "0123456789abcdef";
    std::string result(64U, '\0');
    for (std::size_t index = 0U; index < 32U; ++index) {
        result[index * 2U] = digits[digest[index] >> 4U];
        result[index * 2U + 1U] = digits[digest[index] & 0x0fU];
    }
    return result;
}

void write_bytes(const std::filesystem::path& path, std::span<const std::byte> bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    REQUIRE(output.good());
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

[[nodiscard]] EngineMetadata metadata_for(std::span<const std::byte> package) {
    EngineMetadata metadata;
    metadata.id = "fixture-engine";
    metadata.kind = EngineKind::other;
    metadata.display_name = "Fixture engine";
    metadata.description = "A safe local engine fixture.";
    metadata.version = "1.0.0-fixture";
    metadata.package_size_bytes = package.size();
    metadata.installed_size_bytes = 0U;
    metadata.dependencies = std::vector<EngineDependency>{};
    metadata.supported_platforms = EngineManager::current_platform()
                                       ? std::vector<EnginePlatform>{*EngineManager::current_platform()}
                                       : std::vector<EnginePlatform>{};
    metadata.capabilities = std::vector<std::string>{"fixture"};
    metadata.checksum = EngineChecksum{"sha256", sha256(package)};
    return metadata;
}

[[nodiscard]] EngineInstallPlan plan_for(const std::filesystem::path& artifact,
                                         std::span<const std::byte> package,
                                         const EngineMetadata& metadata) {
    return EngineInstallPlan{.plan_token = 1U,
                             .engine_id = metadata.id,
                             .version = *metadata.version,
                             .local_artifact = artifact,
                             .artifact_size_bytes = package.size(),
                             .required_free_space_bytes = package.size(),
                             .checksum = *metadata.checksum,
                             .signature_state = EngineSignatureState::not_provided};
}

[[nodiscard]] bool failed_with(const auto& result, EngineManagerErrorCode code) {
    return std::holds_alternative<EngineManagerError>(result) && std::get<EngineManagerError>(result).code == code;
}

[[nodiscard]] std::vector<std::byte> make_symlink_tar() {
    std::array<char, 512U> header{};
    constexpr std::string_view name = "model-link";
    constexpr std::string_view target = "outside-model";
    std::memcpy(header.data(), name.data(), name.size());
    std::memcpy(header.data() + 157U, target.data(), target.size());
    header[156U] = '2';
    std::memcpy(header.data() + 257U, "ustar", 5U);
    std::memcpy(header.data() + 263U, "00", 2U);
    for (std::size_t index = 100U; index < 108U; ++index) header[index] = '0';
    for (std::size_t index = 108U; index < 124U; ++index) header[index] = '0';
    for (std::size_t index = 124U; index < 136U; ++index) header[index] = '0';
    for (std::size_t index = 136U; index < 148U; ++index) header[index] = '0';
    for (std::size_t index = 148U; index < 156U; ++index) header[index] = ' ';
    std::uint64_t checksum = 0U;
    for (const unsigned char byte : header) checksum += byte;
    auto value = checksum;
    for (std::size_t index = 155U; index > 147U; --index) {
        if (index == 155U) header[index] = '\0';
        else if (index == 154U) header[index] = ' ';
        else {
            header[index] = static_cast<char>('0' + (value & 7U));
            value >>= 3U;
        }
    }
    std::vector<std::byte> result;
    result.reserve(3U * 512U);
    for (const char byte : header) result.push_back(static_cast<std::byte>(static_cast<unsigned char>(byte)));
    result.insert(result.end(), 1'024U, std::byte{});
    return result;
}

TEST_CASE("Local archive engine installation persists complete verified metadata and leases the directory") {
    TemporaryDirectory temporary;
    const auto package = archive_inspector_fixture::make_tar("data/model.bin", "immutable model data");
    const auto artifact = temporary.path() / "engine.tar";
    write_bytes(artifact, package);
    auto metadata = metadata_for(package);
    auto store = std::make_shared<LocalArchiveEngineStore>(temporary.path() / "app-data" / "engines");

    const auto installed_result = store->install(plan_for(artifact, package, metadata), metadata);
    REQUIRE(std::holds_alternative<InstalledEngineRecord>(installed_result));
    const auto installed = std::get<InstalledEngineRecord>(installed_result);
    CHECK(installed.metadata.id == metadata.id);
    CHECK(installed.metadata.description == metadata.description);
    CHECK(installed.metadata.dependencies == metadata.dependencies);
    CHECK(installed.metadata.capabilities == metadata.capabilities);
    CHECK(installed.installed_size_bytes == std::string_view("immutable model data").size());
    CHECK(std::filesystem::is_regular_file(installed.install_path / "data" / "model.bin"));

    const auto listed_result = store->list_installed();
    REQUIRE(std::holds_alternative<std::vector<InstalledEngineRecord>>(listed_result));
    const auto& listed = std::get<std::vector<InstalledEngineRecord>>(listed_result);
    REQUIRE(listed.size() == 1U);
    CHECK(listed.front().metadata.version == metadata.version);
    CHECK(listed.front().verification.checksum.hexadecimal_digest == metadata.checksum->hexadecimal_digest);

    auto activation_result = store->activate(installed);
    REQUIRE(std::holds_alternative<std::shared_ptr<void>>(activation_result));
    auto activation = std::get<std::shared_ptr<void>>(std::move(activation_result));
    auto lease = std::static_pointer_cast<InstalledEngineDirectoryLease>(activation);
    CHECK(lease->path() == installed.install_path);
    CHECK(lease->metadata().id == metadata.id);

    EngineRemovePlan remove_plan{.plan_token = 2U,
                                 .engine_id = installed.metadata.id,
                                 .installed_version = *installed.metadata.version,
                                 .install_path = installed.install_path,
                                 .reclaimable_bytes = installed.installed_size_bytes};
    CHECK(failed_with(store->remove(remove_plan), EngineManagerErrorCode::conflict));
    lease.reset();
    activation.reset();
    CHECK(std::get<bool>(store->remove(remove_plan)));
    CHECK(std::get<std::vector<InstalledEngineRecord>>(store->list_installed()).empty());
}

TEST_CASE("Local archive engine installation rehashes exact bounded bytes and does not commit a mismatch") {
    TemporaryDirectory temporary;
    const auto package = archive_inspector_fixture::make_tar("model.bin", "model");
    const auto artifact = temporary.path() / "engine.tar";
    write_bytes(artifact, package);
    auto metadata = metadata_for(package);
    auto install_plan = plan_for(artifact, package, metadata);
    install_plan.checksum.hexadecimal_digest.assign(64U, '0');
    LocalArchiveEngineStore store(temporary.path() / "app-data" / "engines");

    const auto result = store.install(install_plan, metadata);
    CHECK(failed_with(result, EngineManagerErrorCode::integrity_failure));
    CHECK_FALSE(std::filesystem::exists(store.install_root() / metadata.id));
    CHECK(std::get<std::vector<InstalledEngineRecord>>(store.list_installed()).empty());
}

TEST_CASE("Local archive engine installation rejects unsafe archive members before committing") {
    TemporaryDirectory temporary;
    const auto package = archive_inspector_fixture::make_tar("../outside.bin", "must not escape");
    const auto artifact = temporary.path() / "engine.tar";
    write_bytes(artifact, package);
    auto metadata = metadata_for(package);
    LocalArchiveEngineStore store(temporary.path() / "app-data" / "engines");

    const auto result = store.install(plan_for(artifact, package, metadata), metadata);
    CHECK(failed_with(result, EngineManagerErrorCode::integrity_failure));
    CHECK_FALSE(std::filesystem::exists(temporary.path() / "outside.bin"));
    CHECK_FALSE(std::filesystem::exists(store.install_root() / metadata.id));
}

TEST_CASE("Local archive engine installation rejects linked archive members") {
    TemporaryDirectory temporary;
    const auto package = make_symlink_tar();
    const auto artifact = temporary.path() / "engine.tar";
    write_bytes(artifact, package);
    auto metadata = metadata_for(package);
    LocalArchiveEngineStore store(temporary.path() / "app-data" / "engines");

    const auto result = store.install(plan_for(artifact, package, metadata), metadata);
    CHECK(failed_with(result, EngineManagerErrorCode::integrity_failure));
    CHECK_FALSE(std::filesystem::exists(temporary.path() / "outside-model"));
    CHECK_FALSE(std::filesystem::exists(store.install_root() / metadata.id));
}

TEST_CASE("Local archive engine manifests reject altered installed files and preserve them on removal failure") {
    TemporaryDirectory temporary;
    const auto package = archive_inspector_fixture::make_tar("model.bin", "verified model");
    const auto artifact = temporary.path() / "engine.tar";
    write_bytes(artifact, package);
    auto metadata = metadata_for(package);
    LocalArchiveEngineStore store(temporary.path() / "app-data" / "engines");
    const auto install_result = store.install(plan_for(artifact, package, metadata), metadata);
    REQUIRE(std::holds_alternative<InstalledEngineRecord>(install_result));
    const auto installed = std::get<InstalledEngineRecord>(install_result);
    const auto installed_file = installed.install_path / "model.bin";
    std::filesystem::permissions(installed_file, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::add);
    {
        std::ofstream output(installed_file, std::ios::binary | std::ios::trunc);
        REQUIRE(output.good());
        output << "tampered model";
        REQUIRE(output.good());
    }
    EngineRemovePlan remove_plan{.plan_token = 3U,
                                 .engine_id = installed.metadata.id,
                                 .installed_version = *installed.metadata.version,
                                 .install_path = installed.install_path,
                                 .reclaimable_bytes = installed.installed_size_bytes};

    const auto listed = store.list_installed();
    REQUIRE(std::holds_alternative<std::vector<InstalledEngineRecord>>(listed));
    CHECK(std::get<std::vector<InstalledEngineRecord>>(listed).empty());
    CHECK(failed_with(store.remove(remove_plan), EngineManagerErrorCode::integrity_failure));
    CHECK(std::filesystem::is_regular_file(installed_file));
}

TEST_CASE("Local archive engine store refuses artifact symlinks") {
#ifndef _WIN32
    TemporaryDirectory temporary;
    const auto package = archive_inspector_fixture::make_tar("model.bin", "model");
    const auto artifact = temporary.path() / "engine.tar";
    const auto link = temporary.path() / "linked-engine.tar";
    write_bytes(artifact, package);
    std::error_code error;
    std::filesystem::create_symlink(artifact, link, error);
    if (error) {
        SUCCEED("The current filesystem does not permit creating a symbolic-link fixture.");
        return;
    }
    auto metadata = metadata_for(package);
    auto install_plan = plan_for(link, package, metadata);
    LocalArchiveEngineStore store(temporary.path() / "app-data" / "engines");
    CHECK(failed_with(store.install(install_plan, metadata), EngineManagerErrorCode::invalid_request));
#else
    SUCCEED("The no-follow artifact implementation uses the Windows reparse-point handle checks.");
#endif
}

} // namespace
