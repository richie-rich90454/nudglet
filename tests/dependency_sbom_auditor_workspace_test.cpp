// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/dependency_sbom_auditor_workspace.h"

#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <array>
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

namespace workspace_detail = nudglet::desktop::dependency_sbom_workspace_detail;

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-dependency-sbom-" + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
        std::filesystem::create_directory(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] std::string path_to_utf8(const std::filesystem::path& path) {
    const auto encoded = path.generic_u8string();
    return std::string(reinterpret_cast<const char*>(encoded.data()), encoded.size());
}

void write_text(const std::filesystem::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) throw std::runtime_error("could not write dependency SBOM test fixture");
}

[[nodiscard]] std::string read_text(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read dependency SBOM test output");
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool contains_choice_item(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (const auto* choice = dynamic_cast<const Fl_Choice*>(child); choice != nullptr) {
            for (int item = 0; item < choice->size(); ++item) {
                const char* text = choice->text(item);
                if (text != nullptr && expected == text) return true;
            }
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_choice_item(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool contains_note(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (const auto* note = dynamic_cast<const Fl_Multiline_Input*>(child);
            note != nullptr && note->value() != nullptr && std::string_view(note->value()).find(expected) != std::string_view::npos) {
            return true;
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_note(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] const Fl_Widget* find_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child) == expected) return child;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_label(*nested, expected); found != nullptr) return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Dependency SBOM Auditor workspace exposes explicit bounded exports") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::DependencySbomAuditorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Dependency SBOM Auditor"));
    CHECK(contains_label(*page, "Generate SBOM"));
    CHECK(contains_label(*page, "Choose output file…"));
    CHECK(contains_label(*page, "Export SBOM…"));
    CHECK(contains_label(*page, "Cancel operation"));
    CHECK(contains_note(*page, "Output is limited to 8 MiB"));
    CHECK(contains_note(*page, "never replaces an existing file"));
    CHECK(contains_note(*page, "exact byte-for-byte readback"));

    CHECK(contains_choice_item(*page, "SPDX JSON 2.3"));
    CHECK(contains_choice_item(*page, "CycloneDX JSON 1.5"));
    CHECK(contains_note(*page, "actual current UTC system-clock time"));

    const auto* reveal_paths = dynamic_cast<const Fl_Check_Button*>(
        find_label(*page, "Reveal project paths and source locators"));
    REQUIRE(reveal_paths != nullptr);
    CHECK(reveal_paths->value() == 0);
    const auto* reveal_values = dynamic_cast<const Fl_Check_Button*>(
        find_label(*page, "Reveal package names, versions, PURLs, and license expressions"));
    REQUIRE(reveal_values != nullptr);
    CHECK(reveal_values->value() == 0);

    const auto* export_button = find_label(*page, "Export SBOM…");
    REQUIRE(export_button != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(export_button) != nullptr);
    CHECK_FALSE(export_button->active());
}

TEST_CASE("Dependency SBOM Auditor workspace audits selected local files and contains read failures") {
    TemporaryDirectory temporary;
    const auto source_path = temporary.path() / "package.json";
    constexpr std::string_view source_contents =
        R"({"name":"workspace-demo","version":"1.0.0","license":"MIT","dependencies":{"alpha":"^1"}})";
    write_text(source_path, source_contents);

    const std::array documents{workspace_detail::SelectedDocument{
        path_to_utf8(source_path), "package.json", nudglet::diagnostics::DependencySbomFormat::npm_package_json}};
    const auto audited = workspace_detail::audit_selected_documents(path_to_utf8(temporary.path()), documents);
    REQUIRE(audited.report.has_value());
    CHECK_FALSE(audited.error.has_value());
    CHECK(audited.report->project_name == "workspace-demo");
    CHECK(read_text(source_path) == source_contents);

    const auto missing_path = temporary.path() / "missing-package.json";
    const std::array missing_documents{workspace_detail::SelectedDocument{
        path_to_utf8(missing_path), "missing-package.json",
        nudglet::diagnostics::DependencySbomFormat::npm_package_json}};
    const auto failed_read = workspace_detail::audit_selected_documents(
        path_to_utf8(temporary.path()), missing_documents);
    CHECK_FALSE(failed_read.report.has_value());
    REQUIRE(failed_read.error.has_value());
    CHECK(failed_read.error->code == nudglet::OperationErrorCode::invalid_input);

    const workspace_detail::DocumentReader injected_failure =
        [](const auto&, std::string_view, std::stop_token) {
            return workspace_detail::DocumentReadResult{
                std::nullopt, nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                    "A selected dependency document could not be read completely."}};
        };
    const auto io_failure = workspace_detail::audit_selected_documents(
        path_to_utf8(temporary.path()), documents, {}, {}, injected_failure);
    CHECK_FALSE(io_failure.report.has_value());
    REQUIRE(io_failure.error.has_value());
    CHECK(io_failure.error->code == nudglet::OperationErrorCode::io_error);
}

TEST_CASE("Dependency SBOM Auditor workspace cancellation discards partial audit state") {
    const std::array documents{workspace_detail::SelectedDocument{
        "unused/package.json", "package.json", nudglet::diagnostics::DependencySbomFormat::npm_package_json}};
    std::stop_source cancellation;
    bool read_started = false;
    const workspace_detail::DocumentReader reader = [&](const auto&, std::string_view, std::stop_token) {
        read_started = true;
        cancellation.request_stop();
        return workspace_detail::DocumentReadResult{std::string(R"({"name":"partial"})"), std::nullopt};
    };

    const auto result = workspace_detail::audit_selected_documents(
        "unused", documents, cancellation.get_token(), {}, reader);
    CHECK(read_started);
    CHECK_FALSE(result.report.has_value());
    REQUIRE(result.error.has_value());
    CHECK(result.error->code == nudglet::OperationErrorCode::cancelled);
    CHECK(result.error->message.find("Partial results were discarded") != std::string::npos);
}

TEST_CASE("Dependency SBOM Auditor workspace keeps package values and source locations hidden by default") {
    nudglet::diagnostics::DependencySbomComponent component;
    component.name = "private-package-name";
    component.version = "9.8.7-private";

    const auto hidden_value = workspace_detail::component_value_for_display(component, false);
    CHECK(hidden_value == "[package value hidden]");
    CHECK(hidden_value.find("private-package-name") == std::string::npos);
    CHECK(hidden_value.find("9.8.7-private") == std::string::npos);

    const auto shown_value = workspace_detail::component_value_for_display(component, true);
    CHECK(shown_value.find("private-package-name") != std::string::npos);
    CHECK(shown_value.find("9.8.7-private") != std::string::npos);

    const auto hidden_path = workspace_detail::source_detail_for_display(
        "private/root/package.json", "/dependencies/private-package-name", false);
    CHECK(hidden_path == "Source path and locator: hidden");
    CHECK(hidden_path.find("private/root") == std::string::npos);

    const auto shown_path = workspace_detail::source_detail_for_display(
        "private/root/package.json", "/dependencies/private-package-name", true);
    CHECK(shown_path.find("private/root/package.json") != std::string::npos);
    CHECK(shown_path.find("/dependencies/private-package-name") != std::string::npos);
}

TEST_CASE("Dependency SBOM Auditor workspace gates export and preserves existing output") {
    CHECK_FALSE(workspace_detail::can_start_sbom_export(true, true, true));
    CHECK_FALSE(workspace_detail::can_start_sbom_export(false, false, true));
    CHECK_FALSE(workspace_detail::can_start_sbom_export(false, true, false));
    CHECK(workspace_detail::can_start_sbom_export(false, true, true));

    TemporaryDirectory temporary;
    const auto source_path = temporary.path() / "vcpkg.json";
    constexpr std::string_view source_contents =
        R"({"name":"export-demo","version-string":"1.0.0","license":"MIT","dependencies":["zlib"]})";
    write_text(source_path, source_contents);
    const std::array documents{workspace_detail::SelectedDocument{
        path_to_utf8(source_path), "vcpkg.json", nudglet::diagnostics::DependencySbomFormat::vcpkg_manifest}};
    const auto audited = workspace_detail::audit_selected_documents(path_to_utf8(temporary.path()), documents);
    REQUIRE(audited.report.has_value());

    const auto spdx = workspace_detail::serialize_selected_sbom(
        *audited.report, workspace_detail::SbomFormat::spdx_json, "2026-12-06T12:34:56Z");
    REQUIRE(std::holds_alternative<std::string>(spdx));
    CHECK(std::get<std::string>(spdx).find("SPDX-2.3") != std::string::npos);
    CHECK(std::get<std::string>(spdx).find("2026-12-06T12:34:56Z") != std::string::npos);

    const auto cyclonedx = workspace_detail::serialize_selected_sbom(
        *audited.report, workspace_detail::SbomFormat::cyclonedx_json);
    REQUIRE(std::holds_alternative<std::string>(cyclonedx));
    CHECK(std::get<std::string>(cyclonedx).find("CycloneDX") != std::string::npos);

    const auto spdx_path = temporary.path() / "new.spdx.json";
    const auto spdx_write = workspace_detail::create_new_verified_sbom(
        spdx_path, std::get<std::string>(spdx));
    CHECK(spdx_write.success);
    CHECK(read_text(spdx_path) == std::get<std::string>(spdx));

    const auto cyclonedx_path = temporary.path() / "new.cdx.json";
    const auto cyclonedx_write = workspace_detail::create_new_verified_sbom(
        cyclonedx_path, std::get<std::string>(cyclonedx));
    CHECK(cyclonedx_write.success);
    CHECK(read_text(cyclonedx_path) == std::get<std::string>(cyclonedx));

    const auto existing_path = temporary.path() / "existing.json";
    constexpr std::string_view existing_contents = "preserve existing SBOM";
    write_text(existing_path, existing_contents);
    const auto refused = workspace_detail::create_new_verified_sbom(existing_path, "replacement");
    CHECK_FALSE(refused.success);
    CHECK(refused.message.find("already exists") != std::string::npos);
    CHECK(read_text(existing_path) == existing_contents);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled_path = temporary.path() / "cancelled.json";
    const auto cancelled = workspace_detail::create_new_verified_sbom(
        cancelled_path, "cancelled output", cancellation.get_token());
    CHECK_FALSE(cancelled.success);
    CHECK(cancelled.cancelled);
    CHECK_FALSE(std::filesystem::exists(cancelled_path));
}

