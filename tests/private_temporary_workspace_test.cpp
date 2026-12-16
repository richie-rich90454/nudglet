// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/private_temporary_workspace.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <string>
#include <variant>

namespace {

std::filesystem::path make_test_root() {
    const auto canonical_temp = std::filesystem::canonical(std::filesystem::temp_directory_path());
    const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
    // Short prefix keeps the 65-level traversal fixture under the legacy Windows MAX_PATH limit.
    const auto path = canonical_temp / ("npw-" + std::to_string(nonce));
    std::filesystem::create_directory(path);
#if !defined(_WIN32)
    std::filesystem::permissions(path, std::filesystem::perms::owner_all,
                                 std::filesystem::perm_options::replace);
#endif
    return path;
}

} // namespace

TEST_CASE("private temporary workspaces use generated paths and clean up without following links") {
    namespace fs = std::filesystem;
    using nudglet::OperationError;
    using nudglet::OperationErrorCode;
    using nudglet::platform::PrivateTemporaryWorkspace;
    using nudglet::platform::TemporaryArtifactKind;

    const fs::path root = make_test_root();
    const fs::path outside_file = root.parent_path() / (root.filename().string() + "-outside.txt");
    {
        std::ofstream outside_stream(outside_file, std::ios::binary);
        REQUIRE(outside_stream.good());
        outside_stream << "keep";
    }

    fs::path workspace_path;
    {
        auto created = PrivateTemporaryWorkspace::create(root);
        REQUIRE(std::holds_alternative<PrivateTemporaryWorkspace>(created));
        auto& workspace = std::get<PrivateTemporaryWorkspace>(created);
        workspace_path = workspace.directory();
        CHECK(workspace_path.parent_path() == root);
        CHECK(fs::is_directory(workspace_path));

        auto pdf_path = workspace.allocate_file_path(TemporaryArtifactKind::pdf);
        auto json_path = workspace.allocate_file_path(TemporaryArtifactKind::json);
        REQUIRE(std::holds_alternative<fs::path>(pdf_path));
        REQUIRE(std::holds_alternative<fs::path>(json_path));
        CHECK(std::get<fs::path>(pdf_path).parent_path() == workspace_path);
        CHECK(std::get<fs::path>(json_path).parent_path() == workspace_path);
        CHECK(std::get<fs::path>(pdf_path).extension() == ".pdf");
        CHECK(std::get<fs::path>(json_path).extension() == ".json");
        CHECK(std::get<fs::path>(pdf_path) != std::get<fs::path>(json_path));
        CHECK_FALSE(fs::exists(std::get<fs::path>(pdf_path)));

        auto child_directory = workspace.create_child_directory();
        REQUIRE(std::holds_alternative<fs::path>(child_directory));
        const fs::path nested_directory = std::get<fs::path>(child_directory);
        CHECK(nested_directory.parent_path() == workspace_path);
        CHECK(fs::is_directory(nested_directory));

        {
            std::ofstream pdf_stream(std::get<fs::path>(pdf_path), std::ios::binary);
            REQUIRE(pdf_stream.good());
            pdf_stream << "worker artifact";
        }
        {
            std::ofstream nested_stream(nested_directory / "nested-data", std::ios::binary);
            REQUIRE(nested_stream.good());
            nested_stream << "nested worker artifact";
        }

        const fs::path link_path = workspace_path / "outside-link";
        std::error_code symlink_error;
        fs::create_symlink(outside_file, link_path, symlink_error);
        if (!symlink_error) CHECK(fs::is_symlink(fs::symlink_status(link_path)));

        const auto cleaned = workspace.cleanup();
        REQUIRE(std::holds_alternative<std::monostate>(cleaned));
        CHECK_FALSE(fs::exists(workspace_path));
        CHECK(fs::exists(outside_file));
    }

    // Also exercise the RAII path when callers omit explicit cleanup.
    fs::path raii_workspace;
    {
        auto created = PrivateTemporaryWorkspace::create(root);
        REQUIRE(std::holds_alternative<PrivateTemporaryWorkspace>(created));
        auto& workspace = std::get<PrivateTemporaryWorkspace>(created);
        raii_workspace = workspace.directory();
        auto artifact = workspace.allocate_file_path();
        REQUIRE(std::holds_alternative<fs::path>(artifact));
        std::ofstream stream(std::get<fs::path>(artifact), std::ios::binary);
        REQUIRE(stream.good());
        stream << "raii cleanup";
    }
    CHECK_FALSE(fs::exists(raii_workspace));
    CHECK(fs::exists(outside_file));

    const fs::path symlink_root = root.parent_path() / (root.filename().string() + "-alias");
    std::error_code symlink_error;
    fs::create_directory_symlink(root, symlink_root, symlink_error);
    if (!symlink_error) {
        const auto rejected = PrivateTemporaryWorkspace::create(symlink_root);
        CHECK(std::holds_alternative<OperationError>(rejected));
        if (const auto* error = std::get_if<OperationError>(&rejected)) {
            CHECK((error->code == OperationErrorCode::io_error ||
                   error->code == OperationErrorCode::permission_denied));
        }
        fs::remove(symlink_root, symlink_error);
    }

    fs::remove(outside_file);
    fs::remove_all(root);
}

TEST_CASE("private temporary workspace cleanup bounds nested directory traversal") {
    namespace fs = std::filesystem;
    using nudglet::OperationError;
    using nudglet::platform::PrivateTemporaryWorkspace;

    const fs::path root = make_test_root();
    auto created = PrivateTemporaryWorkspace::create(root);
    REQUIRE(std::holds_alternative<PrivateTemporaryWorkspace>(created));
    auto& workspace = std::get<PrivateTemporaryWorkspace>(created);
    const fs::path workspace_path = workspace.directory();

    fs::path nested = workspace_path;
    for (std::size_t depth = 0U; depth < 65U; ++depth) {
        nested /= "x";
        std::error_code create_error;
        fs::create_directory(nested, create_error);
        REQUIRE_FALSE(create_error);
    }

    const auto bounded_cleanup = workspace.cleanup();
    CHECK(std::holds_alternative<OperationError>(bounded_cleanup));
    CHECK(fs::is_directory(workspace_path));

    std::error_code remove_error;
    fs::remove_all(workspace_path / "x", remove_error);
    REQUIRE_FALSE(remove_error);
    const auto retry_cleanup = workspace.cleanup();
    REQUIRE(std::holds_alternative<std::monostate>(retry_cleanup));
    CHECK_FALSE(fs::exists(workspace_path));
    fs::remove_all(root);
}

