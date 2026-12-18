// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/release_artifact_preflight_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>

namespace {

namespace workspace = nudglet::desktop::release_artifact_preflight_workspace_detail;
namespace diagnostics = nudglet::diagnostics;

class TemporaryPackage final {
public:
    TemporaryPackage() {
        static std::atomic<unsigned long long> sequence{};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = std::filesystem::temp_directory_path() /
                ("nudglet-release-preflight-workspace-" + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
        std::filesystem::create_directories(root_);
    }

    ~TemporaryPackage() {
        std::error_code ignored;
        std::filesystem::remove_all(root_, ignored);
    }

    TemporaryPackage(const TemporaryPackage&) = delete;
    TemporaryPackage& operator=(const TemporaryPackage&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    void write(std::string_view relative_path, std::string_view contents) const {
        const auto path = root_ / std::filesystem::path(relative_path);
        std::filesystem::create_directories(path.parent_path());
        std::ofstream output(path, std::ios::binary | std::ios::trunc);
        output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        if (!output) throw std::runtime_error("could not write release preflight fixture");
    }

private:
    std::filesystem::path root_;
};

[[nodiscard]] diagnostics::ReleaseArtifactPreflightOptions profile() {
    diagnostics::ReleaseArtifactPreflightOptions options;
    options.platform = diagnostics::ReleaseArtifactPlatform::linux;
    options.architecture = diagnostics::ReleaseArtifactArchitecture::x86_64;
    options.expected_version = "1.2.3";
    options.required_resources = {"share/app/resource.dat"};
    options.required_license_paths = {"LICENSE"};
    options.version_metadata = {{"VERSION", diagnostics::ReleaseArtifactVersionFormat::plain_text}};
    options.maximum_package_size_bytes = 8U << 20U;
    return options;
}

[[nodiscard]] std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read release preflight fixture");
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child->label() != nullptr &&
            std::string_view(child->label()).find(expected) != std::string_view::npos) return true;
        // Read-only report text lives in Fl_Multiline_Output::value() (an Fl_Input
        // subclass), which is user-visible even though it is not a widget label.
        if (const auto* input = dynamic_cast<const Fl_Input*>(child);
            input != nullptr && input->value() != nullptr &&
            std::string_view(input->value()).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) return true;
    }
    return false;
}

[[nodiscard]] const Fl_Widget* find_button(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (const auto* button = dynamic_cast<const Fl_Button*>(child);
            button != nullptr && button->label() != nullptr && expected == button->label()) return button;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_button(*nested, expected); found != nullptr) return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Release Artifact Preflight workspace starts private and exposes no package-output action") {
    Fl_Tabs tabs(0, 0, 1200, 850);
    nudglet::desktop::ReleaseArtifactPreflightWorkspace page(tabs);

    REQUIRE(tabs.children() == 1);
    const auto* workspace_page = dynamic_cast<const Fl_Group*>(tabs.child(0));
    REQUIRE(workspace_page != nullptr);
    CHECK(contains_label(*workspace_page, "No package folder selected; its full path stays hidden."));
    CHECK(contains_label(*workspace_page, "The scan is read-only and does not launch files."));
    CHECK(contains_label(*workspace_page, "No complete package review is available."));
    CHECK(find_button(*workspace_page, "Run release preflight") != nullptr);
    CHECK(find_button(*workspace_page, "Export") == nullptr);
    CHECK(find_button(*workspace_page, "Save") == nullptr);

    const auto selected_label = workspace::package_selection_label(true);
    CHECK(selected_label.find("full path is hidden") != std::string::npos);
    CHECK(selected_label.find("C:\\Users\\") == std::string::npos);
}

TEST_CASE("Release Artifact Preflight workspace reviews an explicit local package without changing it") {
    TemporaryPackage package;
    package.write("VERSION", "1.2.3\n");
    package.write("LICENSE", "license text that must stay unchanged\n");

    const auto options = profile();
    const auto result = workspace::review_local_package(package.root(), options);
    REQUIRE(result.report.has_value());
    CHECK_FALSE(result.error.has_value());
    CHECK(result.report->platform == diagnostics::ReleaseArtifactPlatform::linux);
    CHECK(result.report->architecture == diagnostics::ReleaseArtifactArchitecture::x86_64);
    CHECK(result.report->expected_version == "1.2.3");
    CHECK(std::filesystem::is_regular_file(package.root() / "VERSION"));
    CHECK(read_file(package.root() / "VERSION") == "1.2.3\n");
    CHECK(read_file(package.root() / "LICENSE") == "license text that must stay unchanged\n");
    CHECK_FALSE(std::filesystem::exists(package.root() / "release-preflight-report.json"));

    const auto hidden_relative_path = workspace::package_relative_path_for_display("share/private/resource.dat");
    CHECK(hidden_relative_path == "share/private/resource.dat");
    CHECK(hidden_relative_path.find(package.root().string()) == std::string::npos);
    CHECK(workspace::package_relative_path_for_display({}) == "(package-level)");
}

TEST_CASE("Release Artifact Preflight workspace discards a report when cancellation arrives during review") {
    TemporaryPackage package;
    std::stop_source cancellation;
    bool runner_called = false;
    const workspace::PreflightRunner runner = [&](const auto&, const auto& options, std::stop_token) {
        runner_called = true;
        cancellation.request_stop();
        diagnostics::ReleaseArtifactPreflightReport partial;
        partial.expected_version = options.expected_version;
        return nudglet::OperationResult<diagnostics::ReleaseArtifactPreflightReport>(std::move(partial));
    };

    const auto result = workspace::review_local_package(
        package.root(), profile(), cancellation.get_token(), {}, runner);
    CHECK(runner_called);
    CHECK_FALSE(result.report.has_value());
    REQUIRE(result.error.has_value());
    CHECK(result.error->code == nudglet::OperationErrorCode::cancelled);
    CHECK(result.error->message.find("No partial report") != std::string::npos);

    std::stop_source already_cancelled;
    already_cancelled.request_stop();
    bool unexpectedly_called = false;
    const workspace::PreflightRunner not_started = [&](const auto&, const auto&, std::stop_token) {
        unexpectedly_called = true;
        return nudglet::OperationResult<diagnostics::ReleaseArtifactPreflightReport>(
            diagnostics::ReleaseArtifactPreflightReport{});
    };
    const auto before_start = workspace::review_local_package(
        package.root(), profile(), already_cancelled.get_token(), {}, not_started);
    CHECK_FALSE(unexpectedly_called);
    CHECK_FALSE(before_start.report.has_value());
    REQUIRE(before_start.error.has_value());
    CHECK(before_start.error->code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Release Artifact Preflight workspace contains injected errors and exceptions without path disclosure") {
    TemporaryPackage package;
    const auto private_path = package.root().string();
    const workspace::PreflightRunner failed_runner = [&](const auto&, const auto&, std::stop_token) {
        return nudglet::OperationResult<diagnostics::ReleaseArtifactPreflightReport>(nudglet::OperationError{
            nudglet::OperationErrorCode::io_error, "Read failed at " + private_path + "/private.bin"});
    };
    const auto failed = workspace::review_local_package(package.root(), profile(), {}, {}, failed_runner);
    CHECK_FALSE(failed.report.has_value());
    REQUIRE(failed.error.has_value());
    CHECK(failed.error->code == nudglet::OperationErrorCode::io_error);
    const auto public_error = workspace::public_review_error_message(failed.error->code);
    CHECK(public_error.find(private_path) == std::string::npos);
    CHECK(public_error.find("private.bin") == std::string::npos);

    const workspace::PreflightRunner throwing_runner = [](const auto&, const auto&, std::stop_token)
        -> nudglet::OperationResult<diagnostics::ReleaseArtifactPreflightReport> {
        throw std::runtime_error("private package path must not escape");
    };
    const auto thrown = workspace::review_local_package(package.root(), profile(), {}, {}, throwing_runner);
    CHECK_FALSE(thrown.report.has_value());
    REQUIRE(thrown.error.has_value());
    CHECK(thrown.error->code == nudglet::OperationErrorCode::internal_error);
    CHECK(workspace::public_review_error_message(thrown.error->code).find("private package path") ==
          std::string::npos);
}

TEST_CASE("Release Artifact Preflight workspace safely escapes untrusted package-relative display paths") {
    const std::string control_path = "assets/first\nsecond\tname\xE2\x80\xAE.exe";
    const auto displayed = workspace::package_relative_path_for_display(control_path);
    CHECK(displayed.find('\n') == std::string::npos);
    CHECK(displayed.find('\t') == std::string::npos);
    CHECK(displayed.find("\\x0A") != std::string::npos);
    CHECK(displayed.find("\\x09") != std::string::npos);
    CHECK(displayed.find("\\u202E") != std::string::npos);
}
