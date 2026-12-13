// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/platform/user_directories.h"

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#if !defined(_WIN32)
#include <sys/stat.h>
#endif

namespace {

class TemporaryTreeCleanup final {
public:
    explicit TemporaryTreeCleanup(std::filesystem::path path) : path_(std::move(path)) {}
    ~TemporaryTreeCleanup() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

private:
    std::filesystem::path path_;
};

[[nodiscard]] std::filesystem::path unique_test_parent(std::string_view prefix) {
    std::error_code error;
    const auto root = std::filesystem::canonical(std::filesystem::temp_directory_path(), error);
    if (error || root.empty()) return {};
    const auto unique = std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    return root / (std::string(prefix) + unique);
}

} // namespace

TEST_CASE("per-user application directories resolve without creating them") {
    for (const auto kind : {nudglet::platform::ApplicationDirectoryKind::data,
                            nudglet::platform::ApplicationDirectoryKind::configuration,
                            nudglet::platform::ApplicationDirectoryKind::cache}) {
        const auto result = nudglet::platform::user_application_directory(kind);
        if (std::holds_alternative<std::filesystem::path>(result)) {
            const auto& path = std::get<std::filesystem::path>(result);
            CHECK(path.is_absolute());
            CHECK(path == path.lexically_normal());
        } else {
            CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::unsupported);
        }
    }
}

TEST_CASE("private application directories are created with restricted access") {
    const auto parent = unique_test_parent("nudglet-directory-test-");
    REQUIRE_FALSE(parent.empty());
    TemporaryTreeCleanup cleanup(parent);
    const auto target = parent / "private";
    std::error_code error;
    REQUIRE(std::filesystem::create_directories(parent, error));
    REQUIRE_FALSE(error);

    const auto result = nudglet::platform::ensure_private_directory(target);
    REQUIRE(std::holds_alternative<std::filesystem::path>(result));
    CHECK(std::get<std::filesystem::path>(result) == target);
    CHECK(std::filesystem::is_directory(target));
#if !defined(_WIN32)
    struct stat information {};
    REQUIRE(::stat(target.c_str(), &information) == 0);
    CHECK((information.st_mode & (S_IRWXG | S_IRWXO)) == 0);
#endif

}

#if !defined(_WIN32)
TEST_CASE("private application directory creation rejects a symlink component") {
    const auto parent = unique_test_parent("nudglet-directory-link-test-");
    REQUIRE_FALSE(parent.empty());
    TemporaryTreeCleanup cleanup(parent);
    const auto actual = parent / "actual";
    const auto link = parent / "linked";
    std::error_code error;
    REQUIRE(std::filesystem::create_directories(actual, error));
    REQUIRE_FALSE(error);
    std::filesystem::create_directory_symlink(actual, link, error);
    REQUIRE_FALSE(error);

    const auto result = nudglet::platform::ensure_private_directory(link / "child");
    CHECK(std::holds_alternative<nudglet::OperationError>(result));
}
#endif
