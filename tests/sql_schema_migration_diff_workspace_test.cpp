// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/sql_schema_migration_diff_workspace.h"

#include "nudglet/diagnostics/sql_schema_migration_diff.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

template <typename WidgetType>
void collect_widgets(Fl_Group& group, std::vector<WidgetType*>& widgets) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) widgets.push_back(match);
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            collect_widgets(*nested, widgets);
        }
    }
}

template <typename WidgetType>
WidgetType* find_widget(Fl_Group& group, std::string_view label_fragment) {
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
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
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

struct WorkspaceControls final {
    std::vector<Fl_Choice*> choices;
    std::vector<Fl_Multiline_Input*> editable_inputs;
    std::vector<Fl_Multiline_Input*> readonly_outputs;
    Fl_Button* analyze{};
    Fl_Button* cancel{};
    Fl_Hold_Browser* findings{};
    Fl_Check_Button* reveal_identifiers{};
    Fl_Box* status{};
};

WorkspaceControls find_controls(Fl_Group& page) {
    WorkspaceControls controls;
    collect_widgets(page, controls.choices);

    std::vector<Fl_Multiline_Input*> multiline_inputs;
    collect_widgets(page, multiline_inputs);
    for (auto* input : multiline_inputs) {
        if (input->readonly() != 0) controls.readonly_outputs.push_back(input);
        else controls.editable_inputs.push_back(input);
    }

    controls.analyze = find_widget<Fl_Button>(page, "Analyze locally");
    controls.cancel = find_widget<Fl_Button>(page, "Cancel analysis");
    controls.findings = find_widget<Fl_Hold_Browser>(page, "");
    controls.reveal_identifiers = find_widget<Fl_Check_Button>(page, "Reveal parsed object identifiers");
    controls.status = find_widget<Fl_Box>(page, "Ready. SQL is parsed locally");
    return controls;
}

template <typename Predicate>
bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        Fl::wait(0.01);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

std::string read_text_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read SQL workspace fixture");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

void write_text_file(const std::filesystem::path& path, std::string_view contents) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(contents.data(), static_cast<std::streamsize>(contents.size()));
    if (!output) throw std::runtime_error("could not write SQL workspace fixture");
}

std::vector<std::filesystem::path> directory_entries(const std::filesystem::path& directory) {
    std::vector<std::filesystem::path> entries;
    for (const auto& entry : std::filesystem::directory_iterator(directory)) {
        entries.push_back(entry.path().filename());
    }
    std::ranges::sort(entries);
    return entries;
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = root / ("nudglet-sql-diff-workspace-" + std::to_string(nonce) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create SQL workspace test directory", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique SQL workspace test directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

} // namespace

TEST_CASE("SQL Schema Diff desktop review defaults to SQLite and hides identifiers until requested") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::SqlSchemaMigrationDiffWorkspace workspace(tabs);
    auto& page = workspace_page(tabs);
    auto controls = find_controls(page);

    REQUIRE(controls.choices.size() == 3U);
    REQUIRE(controls.editable_inputs.size() == 3U);
    REQUIRE(controls.readonly_outputs.size() >= 2U);
    REQUIRE(controls.analyze != nullptr);
    REQUIRE(controls.cancel != nullptr);
    REQUIRE(controls.findings != nullptr);
    REQUIRE(controls.reveal_identifiers != nullptr);
    REQUIRE(controls.status != nullptr);
    auto* summary = controls.readonly_outputs[0];
    auto* detail = controls.readonly_outputs[1];

    CHECK(controls.choices[0]->value() == 0); // Compare snapshots.
    CHECK(controls.choices[1]->value() == 0); // Paste SQL text.
    CHECK(controls.choices[2]->value() == 0); // SQLite.
    CHECK(controls.reveal_identifiers->value() == 0);
    CHECK(std::string_view(summary->value()).find("hidden by default") != std::string_view::npos);

    constexpr std::string_view previous =
        "CREATE TABLE customer_records (id INTEGER PRIMARY KEY, email TEXT);";
    constexpr std::string_view current =
        "CREATE TABLE customer_records (id INTEGER PRIMARY KEY, email TEXT, private_token TEXT NOT NULL);";
    controls.editable_inputs[0]->value(previous.data());
    controls.editable_inputs[1]->value(current.data());
    controls.editable_inputs[0]->do_callback();
    controls.editable_inputs[1]->do_callback();

    controls.choices[2]->value(1); // PostgreSQL.
    controls.choices[2]->do_callback();
    controls.analyze->do_callback();
    REQUIRE(pump_until([&] { return !controls.cancel->active(); }));

    CHECK(std::string_view(controls.status->label()).find("Analysis complete") != std::string_view::npos);
    CHECK(controls.findings->size() >= 1);
    REQUIRE(std::string_view(controls.findings->text(1)).find("column_added") != std::string_view::npos);
    CHECK(std::string_view(controls.findings->text(1)).find("customer_records") == std::string_view::npos);
    CHECK(std::string_view(controls.findings->text(1)).find("private_token") == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("postgresql schema snapshots") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("private_token") == std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("Object path: hidden") != std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("customer_records") == std::string_view::npos);

    controls.reveal_identifiers->value(1);
    controls.reveal_identifiers->do_callback();
    CHECK(std::string_view(controls.findings->text(1)).find("/tables/customer_records/columns/private_token") !=
          std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("/tables/customer_records/columns/private_token") !=
          std::string_view::npos);

    controls.editable_inputs[1]->value(
        "CREATE TABLE customer_records (id INTEGER PRIMARY KEY, email TEXT, private_token TEXT);");
    controls.editable_inputs[1]->do_callback();
    CHECK(controls.findings->size() == 0);
    CHECK(std::string_view(summary->value()).find("Inputs or analysis options changed") != std::string_view::npos);
    CHECK(controls.reveal_identifiers->value() == 1);
}

TEST_CASE("SQL Schema Diff desktop analyzes PostgreSQL migrations without applying them and discards cancellation") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::SqlSchemaMigrationDiffWorkspace workspace(tabs);
    auto& page = workspace_page(tabs);
    auto controls = find_controls(page);
    REQUIRE(controls.choices.size() == 3U);
    REQUIRE(controls.editable_inputs.size() == 3U);
    REQUIRE(controls.readonly_outputs.size() >= 2U);
    REQUIRE(controls.analyze != nullptr);
    REQUIRE(controls.cancel != nullptr);
    REQUIRE(controls.findings != nullptr);
    REQUIRE(controls.status != nullptr);
    auto* summary = controls.readonly_outputs[0];
    auto* detail = controls.readonly_outputs[1];

    controls.choices[0]->value(1); // Analyze migration.
    controls.choices[0]->do_callback();
    controls.choices[2]->value(1); // PostgreSQL.
    controls.choices[2]->do_callback();
    constexpr std::string_view migration = "DROP TABLE archive_customer_records;";
    controls.editable_inputs[2]->value(migration.data());
    controls.editable_inputs[2]->do_callback();
    controls.analyze->do_callback();
    REQUIRE(pump_until([&] { return !controls.cancel->active(); }));

    CHECK(std::string_view(controls.status->label()).find("Analysis complete") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("one postgresql migration script without applying it") !=
          std::string_view::npos);
    CHECK(controls.findings->size() >= 1);
    REQUIRE(std::string_view(controls.findings->text(1)).find("table_removed") != std::string_view::npos);
    CHECK(std::string_view(controls.findings->text(1)).find("archive_customer_records") == std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("archive_customer_records") == std::string_view::npos);

    std::string long_migration;
    long_migration.reserve(nudglet::diagnostics::kSqlSchemaDiffMaximumInputBytes);
    constexpr std::string_view statement = "DROP TABLE cancellation_probe;\n";
    while (long_migration.size() + statement.size() <=
           nudglet::diagnostics::kSqlSchemaDiffMaximumInputBytes) {
        long_migration.append(statement);
    }
    controls.editable_inputs[2]->value(long_migration.c_str());
    controls.editable_inputs[2]->do_callback();
    controls.analyze->do_callback();
    REQUIRE(controls.cancel->active());
    controls.cancel->do_callback();
    REQUIRE(pump_until([&] { return !controls.cancel->active(); }));

    CHECK(std::string_view(controls.status->label()).find("cancelled") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("No partial report is retained") != std::string_view::npos);
    CHECK(controls.findings->size() == 0);
}

TEST_CASE("SQL Schema Diff desktop reads chosen local snapshots without modifying or creating files") {
    TemporaryDirectory directory;
    const auto previous_path = directory.path() / "previous.sql";
    const auto current_path = directory.path() / "current.sql";
    constexpr std::string_view previous = "CREATE TABLE local_snapshot (id INTEGER PRIMARY KEY);";
    constexpr std::string_view current =
        "CREATE TABLE local_snapshot (id INTEGER PRIMARY KEY, display_name TEXT);";
    write_text_file(previous_path, previous);
    write_text_file(current_path, current);
    const auto entries_before = directory_entries(directory.path());
    std::vector<std::string> picker_titles;

    nudglet::desktop::SqlSchemaMigrationDiffWorkspaceCallbacks callbacks;
    callbacks.choose_input_file = [&](std::string_view title) -> std::optional<std::filesystem::path> {
        picker_titles.emplace_back(title);
        if (title.find("previous") != std::string_view::npos) return previous_path;
        if (title.find("current") != std::string_view::npos) return current_path;
        return std::nullopt;
    };

    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::SqlSchemaMigrationDiffWorkspace workspace(tabs, std::move(callbacks));
    auto& page = workspace_page(tabs);
    auto controls = find_controls(page);
    REQUIRE(controls.choices.size() == 3U);
    REQUIRE(controls.analyze != nullptr);
    REQUIRE(controls.cancel != nullptr);
    REQUIRE(controls.findings != nullptr);
    REQUIRE(controls.status != nullptr);

    controls.choices[1]->value(1); // Select local files.
    controls.choices[1]->do_callback();
    auto* previous_button = find_widget<Fl_Button>(page, "Choose previous...");
    auto* current_button = find_widget<Fl_Button>(page, "Choose current...");
    REQUIRE(previous_button != nullptr);
    REQUIRE(current_button != nullptr);
    previous_button->do_callback();
    current_button->do_callback();
    REQUIRE(picker_titles.size() == 2U);
    CHECK(picker_titles[0].find("previous") != std::string::npos);
    CHECK(picker_titles[1].find("current") != std::string::npos);

    controls.analyze->do_callback();
    REQUIRE(pump_until([&] { return !controls.cancel->active(); }));
    CHECK(std::string_view(controls.status->label()).find("Analysis complete") != std::string_view::npos);
    REQUIRE(controls.findings->size() >= 1);
    CHECK(std::string_view(controls.findings->text(1)).find("column_added") != std::string_view::npos);

    CHECK(read_text_file(previous_path) == previous);
    CHECK(read_text_file(current_path) == current);
    CHECK(directory_entries(directory.path()) == entries_before);
}

