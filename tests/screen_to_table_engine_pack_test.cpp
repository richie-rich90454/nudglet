// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/screen_to_table_workspace.h"

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <utility>
#include <variant>

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{};
        path_ = std::filesystem::temp_directory_path() /
            ("nudglet-screen-table-engine-pack-" +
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

[[nodiscard]] nudglet::engines::EngineMetadata pack_metadata() {
    nudglet::engines::EngineMetadata metadata;
    metadata.id = "local-ocr-pack";
    metadata.kind = nudglet::engines::EngineKind::ocr_language_pack;
    metadata.display_name = "Local OCR pack";
    metadata.version = "1.0";
    return metadata;
}

TEST_CASE("Screen-to-Table resolves only the declared managed OCR tessdata directory") {
    TemporaryDirectory temporary;
    const auto root = temporary.path() / "installed-pack";
    const auto tessdata = root / "tessdata";
    std::filesystem::create_directories(tessdata);
    const nudglet::engines::InstalledEngineDirectoryLease lease(root, pack_metadata());

    const auto resolved = nudglet::desktop::resolve_screen_to_table_language_pack_directory(lease);
    REQUIRE(std::holds_alternative<std::filesystem::path>(resolved));
    CHECK(std::get<std::filesystem::path>(resolved) == tessdata);
}

TEST_CASE("Screen-to-Table rejects incomplete and incorrectly typed managed OCR pack layouts") {
    TemporaryDirectory temporary;
    const auto root = temporary.path() / "installed-pack";
    std::filesystem::create_directories(root);
    const nudglet::engines::InstalledEngineDirectoryLease lease(root, pack_metadata());

    const auto missing = nudglet::desktop::resolve_screen_to_table_language_pack_directory(lease);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(missing));
    CHECK(std::get<nudglet::OperationError>(missing).code == nudglet::OperationErrorCode::not_found);

    std::filesystem::create_directory(root / "tessdata");
    auto wrong_kind = pack_metadata();
    wrong_kind.kind = nudglet::engines::EngineKind::other;
    const nudglet::engines::InstalledEngineDirectoryLease wrong_kind_lease(root, std::move(wrong_kind));
    const auto rejected = nudglet::desktop::resolve_screen_to_table_language_pack_directory(wrong_kind_lease);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(rejected));
    CHECK(std::get<nudglet::OperationError>(rejected).code == nudglet::OperationErrorCode::invalid_input);
}

} // namespace
