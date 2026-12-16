// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/git_patch_inspector_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

namespace {

template <typename WidgetType>
WidgetType* find_widget(Fl_Group& group, std::string_view label_fragment = {}) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) {
            const char* label = child->label();
            if (label_fragment.empty() ||
                (label != nullptr && std::string_view(label).find(label_fragment) != std::string_view::npos)) {
                return match;
            }
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* match = find_widget<WidgetType>(*nested, label_fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

Fl_Group& workspace_page(Fl_Tabs& tabs) {
    REQUIRE(tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(tabs.child(0));
    REQUIRE(page != nullptr);
    return *page;
}

Fl_Box* find_status(Fl_Group& group) {
    const int expected_y = group.y() + 388;
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child); box != nullptr && box->y() == expected_y) return box;
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* box = find_status(*nested); box != nullptr) return box;
        }
    }
    return nullptr;
}

template <typename Predicate>
bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        Fl::wait(0.01);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = root / ("nudglet-git-patch-workspace-" + std::to_string(nonce) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create Git patch workspace test directory", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique Git patch workspace test directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) throw std::runtime_error("could not write Git patch workspace fixture");
}

[[nodiscard]] std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

[[nodiscard]] std::string_view browser_text(const Fl_Browser& browser, int row) {
    const char* text = browser.text(row);
    return text == nullptr ? std::string_view{} : std::string_view(text);
}

} // namespace

TEST_CASE("Git Patch workspace gates dry-run text and repository paths behind explicit reveal controls") {
    constexpr std::string_view private_path = "private/review-only.txt";
    constexpr std::string_view private_text = "private dry-run result 7142";
    const std::string patch = "diff --git a/private/review-only.txt b/private/review-only.txt\n"
                              "new file mode 100644\n"
                              "--- /dev/null\n"
                              "+++ b/private/review-only.txt\n"
                              "@@ -0,0 +1 @@\n"
                              "+private dry-run result 7142\n";

    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::GitPatchInspectorWorkspace workspace(tabs);
    auto& page = workspace_page(tabs);
    auto* patch_text = find_widget<Fl_Multiline_Input>(page, "Patch text");
    auto* inspect = find_widget<Fl_Button>(page, "Inspect patch");
    auto* files = find_widget<Fl_Browser>(page, "Patch files");
    auto* reveal_paths = find_widget<Fl_Check_Button>(page, "Reveal patch paths");
    auto* reveal_text = find_widget<Fl_Check_Button>(page, "Show dry-run source text");
    auto* preview = find_widget<Fl_Multiline_Output>(page, "Selected file dry-run preview");
    auto* status = find_status(page);
    REQUIRE(patch_text != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(files != nullptr);
    REQUIRE(reveal_paths != nullptr);
    REQUIRE(reveal_text != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(status != nullptr);

    CHECK(reveal_paths->value() == 0);
    CHECK(reveal_text->value() == 0);
    patch_text->value(patch.c_str());
    patch_text->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] {
        return files->size() == 1 && std::string_view(status->label()).find("Finished 1 patch file") !=
                                         std::string_view::npos;
    }));

    CHECK(browser_text(*files, 1).find(private_path) == std::string_view::npos);
    CHECK(browser_text(*files, 1).find("path hidden") != std::string_view::npos);
    CHECK(std::string_view(preview->value()).find(private_text) == std::string_view::npos);

    files->value(1);
    files->do_callback();
    CHECK(std::string_view(preview->value()).find(private_text) == std::string_view::npos);
    CHECK(std::string_view(preview->value()).find("opt in") != std::string_view::npos);

    reveal_text->value(1);
    reveal_text->do_callback();
    CHECK(std::string_view(preview->value()).find(private_text) != std::string_view::npos);
    CHECK(browser_text(*files, 1).find(private_path) == std::string_view::npos);

    reveal_paths->value(1);
    reveal_paths->do_callback();
    CHECK(browser_text(*files, 1).find(private_path) != std::string_view::npos);
    CHECK(std::string_view(preview->value()).find(private_text) != std::string_view::npos);
}

TEST_CASE("Git Patch workspace applies conflict resolution only to mapped in-memory context and never writes files") {
    TemporaryDirectory directory;
    const auto private_directory = directory.path() / "private-user";
    std::filesystem::create_directory(private_directory);
    const auto source_path = private_directory / "source-personal.cpp";
    const auto patch_path = private_directory / "review-secret.patch";
    constexpr std::string_view repository_path = "src/confidential/module.cpp";
    const std::string source = "alpha\n"
                               "<<<<<<< ours\n"
                               "ours value\n"
                               "=======\n"
                               "theirs value\n"
                               ">>>>>>> theirs\n"
                               "omega\n";
    const std::string patch = "diff --git a/src/confidential/module.cpp b/src/confidential/module.cpp\n"
                              "--- a/src/confidential/module.cpp\n"
                              "+++ b/src/confidential/module.cpp\n"
                              "@@ -1,7 +1,3 @@\n"
                              " alpha\n"
                              "-<<<<<<< ours\n"
                              "-ours value\n"
                              "-=======\n"
                              "-theirs value\n"
                              "->>>>>>> theirs\n"
                              "+resolved private content\n"
                              " omega\n";
    write_bytes(source_path, source);
    write_bytes(patch_path, patch);

    nudglet::desktop::GitPatchInspectorWorkspaceDependencies dependencies;
    dependencies.choose_patch_file = [patch_path](std::string&) { return std::optional(patch_path); };
    dependencies.choose_source_file = [source_path](std::string&) { return std::optional(source_path); };

    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::GitPatchInspectorWorkspace workspace(tabs, std::move(dependencies));
    auto& page = workspace_page(tabs);
    auto* patch_mode = find_widget<Fl_Choice>(page, "Patch input");
    auto* choose_patch = find_widget<Fl_Button>(page, "Choose patch file");
    auto* patch_label = find_widget<Fl_Box>(page, "No patch file selected");
    auto* choose_source = find_widget<Fl_Button>(page, "Choose source file");
    auto* source_label = find_widget<Fl_Box>(page, "No source file selected");
    auto* repository_path_input = find_widget<Fl_Input>(page, "Patch path");
    auto* add_mapping = find_widget<Fl_Button>(page, "Add mapping");
    auto* sources = find_widget<Fl_Browser>(page, "Selected local files and patch paths");
    auto* inspect = find_widget<Fl_Button>(page, "Inspect patch");
    auto* files = find_widget<Fl_Browser>(page, "Patch files");
    auto* findings = find_widget<Fl_Browser>(page, "Findings");
    auto* reveal_paths = find_widget<Fl_Check_Button>(page, "Reveal patch paths");
    auto* reveal_text = find_widget<Fl_Check_Button>(page, "Show dry-run source text");
    auto* preview = find_widget<Fl_Multiline_Output>(page, "Selected file dry-run preview");
    auto* status = find_status(page);
    REQUIRE(patch_mode != nullptr);
    REQUIRE(choose_patch != nullptr);
    REQUIRE(patch_label != nullptr);
    REQUIRE(choose_source != nullptr);
    REQUIRE(source_label != nullptr);
    REQUIRE(repository_path_input != nullptr);
    REQUIRE(add_mapping != nullptr);
    REQUIRE(sources != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(files != nullptr);
    REQUIRE(findings != nullptr);
    REQUIRE(reveal_paths != nullptr);
    REQUIRE(reveal_text != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(status != nullptr);

    patch_mode->value(1);
    patch_mode->do_callback();
    choose_patch->do_callback();
    CHECK(std::string_view(patch_label->label()).find("local path hidden") != std::string_view::npos);
    CHECK(std::string_view(patch_label->label()).find("review-secret.patch") == std::string_view::npos);

    choose_source->do_callback();
    CHECK(std::string_view(source_label->label()).find("local path hidden") != std::string_view::npos);
    CHECK(std::string_view(source_label->label()).find("source-personal.cpp") == std::string_view::npos);
    repository_path_input->value(repository_path.data());
    add_mapping->do_callback();
    REQUIRE(sources->size() == 1);
    CHECK(browser_text(*sources, 1).find(repository_path) == std::string_view::npos);
    CHECK(browser_text(*sources, 1).find("repository path hidden") != std::string_view::npos);

    inspect->do_callback();
    REQUIRE(pump_until([&] {
        return files->size() == 1 && std::string_view(status->label()).find("Finished 1 patch file") !=
                                         std::string_view::npos;
    }));
    CHECK(browser_text(*files, 1).find(repository_path) == std::string_view::npos);
    CHECK(browser_text(*files, 1).find("path hidden") != std::string_view::npos);
    for (int row = 1; row <= findings->size(); ++row) {
        CHECK(browser_text(*findings, row).find("conflict marker") == std::string_view::npos);
    }
    CHECK(reveal_text->value() == 0);
    CHECK(std::string_view(preview->value()).find("resolved private content") == std::string_view::npos);

    files->value(1);
    files->do_callback();
    reveal_text->value(1);
    reveal_text->do_callback();
    CHECK(std::string_view(preview->value()).find("resolved private content") != std::string_view::npos);
    CHECK(std::string_view(preview->value()).find("<<<<<<<") == std::string_view::npos);

    reveal_paths->value(1);
    reveal_paths->do_callback();
    CHECK(browser_text(*files, 1).find(repository_path) != std::string_view::npos);
    CHECK(browser_text(*sources, 1).find(repository_path) != std::string_view::npos);
    CHECK(std::string_view(patch_label->label()).find("review-secret.patch") == std::string_view::npos);
    CHECK(std::string_view(source_label->label()).find("source-personal.cpp") == std::string_view::npos);

    CHECK(read_bytes(source_path) == source);
    CHECK(read_bytes(patch_path) == patch);
    REQUIRE(std::distance(std::filesystem::directory_iterator(directory.path()),
                          std::filesystem::directory_iterator{}) == 1);
    REQUIRE(std::distance(std::filesystem::directory_iterator(private_directory),
                          std::filesystem::directory_iterator{}) == 2);
}
