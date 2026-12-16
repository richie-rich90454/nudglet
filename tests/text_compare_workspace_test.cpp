// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/text_compare_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Input.H>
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
#include <vector>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Widget>
Widget* find_labeled_widget(Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child).find(fragment) != std::string_view::npos) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_labeled_widget<Widget>(*nested, fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

void collect_multiline_inputs(Fl_Group& group, std::vector<Fl_Multiline_Input*>& inputs) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* input = dynamic_cast<Fl_Multiline_Input*>(child); input != nullptr)
            inputs.push_back(input);
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr)
            collect_multiline_inputs(*nested, inputs);
    }
}

void collect_selection_inputs(Fl_Group& group, std::vector<Fl_Input*>& inputs) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* input = dynamic_cast<Fl_Input*>(child); input != nullptr &&
            dynamic_cast<Fl_Int_Input*>(input) == nullptr &&
            dynamic_cast<Fl_Multiline_Input*>(input) == nullptr) {
            inputs.push_back(input);
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr)
            collect_selection_inputs(*nested, inputs);
    }
}

[[nodiscard]] std::string value_of(const Fl_Multiline_Input& input) {
    return input.value() == nullptr ? std::string{} : std::string(input.value());
}

[[nodiscard]] bool contains(std::string_view text, std::string_view fragment) {
    return text.find(fragment) != std::string_view::npos;
}

template <typename Predicate>
[[nodiscard]] bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        Fl::wait(0.01);
        if (predicate()) return true;
        // Keep the worker and the FLTK timeout loop cooperative on backends
        // where wait() returns immediately while no window is shown.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

struct TemporaryDirectory {
    std::filesystem::path path;

    TemporaryDirectory() {
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path = std::filesystem::temp_directory_path() /
               ("nudglet-text-compare-" + std::to_string(nonce));
        std::error_code error;
        if (!std::filesystem::create_directory(path, error) || error)
            throw std::runtime_error("Could not create the Text Compare workspace test directory.");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path, ignored);
    }
};

void write_file(const std::filesystem::path& path, std::string_view value) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) throw std::runtime_error("Could not create a Text Compare workspace fixture.");
    output.write(value.data(), static_cast<std::streamsize>(value.size()));
    if (!output) throw std::runtime_error("Could not write a Text Compare workspace fixture.");
}

[[nodiscard]] std::string read_file(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("Could not read a Text Compare workspace result.");
    return {std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>()};
}

} // namespace

TEST_CASE("Text Compare workspace runs selective and conflict-reviewed local merges") {
    TemporaryDirectory output_directory;
    auto selected_output_path = output_directory.path / "existing.txt";
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::TextCompareWorkspace workspace(
        parent_tabs, [&selected_output_path](std::string&) -> std::optional<std::filesystem::path> {
            return selected_output_path;
        });

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "Text Compare & Merge");
    CHECK(find_labeled_widget<Fl_Widget>(*page, "inputs are limited to 1 MiB") != nullptr);

    auto* workflow_tabs = dynamic_cast<Fl_Tabs*>(page->child(0));
    REQUIRE(workflow_tabs != nullptr);
    REQUIRE(workflow_tabs->children() == 2);
    auto* compare_page = dynamic_cast<Fl_Group*>(workflow_tabs->child(0));
    auto* merge_page = dynamic_cast<Fl_Group*>(workflow_tabs->child(1));
    REQUIRE(compare_page != nullptr);
    REQUIRE(merge_page != nullptr);
    auto* compare_status = find_labeled_widget<Fl_Box>(*compare_page, "Paste or open UTF-8 text files");
    REQUIRE(compare_status != nullptr);

    std::vector<Fl_Multiline_Input*> compare_fields;
    collect_multiline_inputs(*compare_page, compare_fields);
    REQUIRE(compare_fields.size() == 4);
    auto* original = compare_fields[0];
    auto* revision = compare_fields[1];
    auto* comparison_report = compare_fields[2];
    auto* selective_preview = compare_fields[3];

    std::vector<Fl_Input*> selections;
    collect_selection_inputs(*compare_page, selections);
    REQUIRE(selections.size() == 2);
    auto* change_ids = selections[0];
    auto* group_ids = selections[1];

    auto* compare_button = find_labeled_widget<Fl_Button>(*compare_page, "Compare revisions");
    auto* cancel_button = find_labeled_widget<Fl_Button>(*compare_page, "Cancel");
    auto* preview_button = find_labeled_widget<Fl_Button>(*compare_page, "Build merge preview");
    auto* compare_export = find_labeled_widget<Fl_Button>(*compare_page, "Export to a new file");
    REQUIRE(compare_button != nullptr);
    REQUIRE(cancel_button != nullptr);
    REQUIRE(preview_button != nullptr);
    REQUIRE(compare_export != nullptr);
    CHECK_FALSE(compare_export->active());

    original->value("I like cats");
    original->do_callback();
    revision->value("I like dogs");
    revision->do_callback();
    compare_button->do_callback();
    CHECK_FALSE(compare_button->active());
    CHECK(cancel_button->active());
    REQUIRE(pump_until([&] {
        return compare_button->active() && contains(value_of(*comparison_report), "Changes: 1");
    }));
    CHECK(contains(value_of(*comparison_report), "Original bytes"));
    CHECK(contains(value_of(*comparison_report), "Revision bytes"));

    change_ids->value("1");
    change_ids->do_callback();
    group_ids->value("");
    group_ids->do_callback();
    preview_button->do_callback();
    REQUIRE(pump_until([&] {
        return compare_export->active() && value_of(*selective_preview) == "I like dogs";
    }));
    CHECK(label_of(*compare_export) == "Export to a new file...");
    CHECK(value_of(*original) == "I like cats");
    CHECK(value_of(*revision) == "I like dogs");

    write_file(selected_output_path, "pre-existing destination");
    compare_export->do_callback();
    REQUIRE(pump_until([&] {
        return compare_export->active() && contains(label_of(*compare_status), "already exists");
    }));
    CHECK(read_file(selected_output_path) == "pre-existing destination");

    selected_output_path = output_directory.path / "selective-preview.txt";
    compare_export->do_callback();
    REQUIRE(pump_until([&] {
        return compare_export->active() && contains(label_of(*compare_status), "exported to a new file");
    }));
    CHECK(read_file(selected_output_path) == "I like dogs");

    std::vector<Fl_Multiline_Input*> merge_fields;
    collect_multiline_inputs(*merge_page, merge_fields);
    REQUIRE(merge_fields.size() == 5);
    auto* base = merge_fields[0];
    auto* local = merge_fields[1];
    auto* incoming = merge_fields[2];
    auto* conflict_report = merge_fields[3];
    auto* merge_preview = merge_fields[4];

    auto* merge_button = find_labeled_widget<Fl_Button>(*merge_page, "Build three-way merge");
    auto* conflict_ack = find_labeled_widget<Fl_Check_Button>(*merge_page, "I reviewed every conflict");
    auto* merge_export = find_labeled_widget<Fl_Button>(*merge_page, "Export to a new file");
    auto* merge_status = find_labeled_widget<Fl_Box>(*merge_page, "Paste or open UTF-8 text files");
    REQUIRE(merge_button != nullptr);
    REQUIRE(conflict_ack != nullptr);
    REQUIRE(merge_export != nullptr);
    REQUIRE(merge_status != nullptr);
    CHECK_FALSE(conflict_ack->active());
    CHECK_FALSE(merge_export->active());
    CHECK(label_of(*merge_export) == "Export to a new file...");

    base->value("I like cats");
    base->do_callback();
    local->value("I like dogs");
    local->do_callback();
    incoming->value("I like birds");
    incoming->do_callback();
    merge_button->do_callback();
    REQUIRE(pump_until([&] {
        return merge_button->active() && contains(value_of(*conflict_report), "Conflicts: 1");
    }));

    CHECK(contains(value_of(*conflict_report), "Base: \"cats\""));
    CHECK(contains(value_of(*conflict_report), "Local change"));
    CHECK(contains(value_of(*conflict_report), "\"dogs\""));
    CHECK(contains(value_of(*conflict_report), "Incoming change"));
    CHECK(contains(value_of(*conflict_report), "\"birds\""));
    CHECK(value_of(*merge_preview) == "I like cats");
    CHECK(conflict_ack->active());
    CHECK(conflict_ack->value() == 0);
    CHECK_FALSE(merge_export->active());

    conflict_ack->value(1);
    conflict_ack->do_callback();
    CHECK(merge_export->active());

    selected_output_path = output_directory.path / "reviewed-merge.txt";
    merge_export->do_callback();
    REQUIRE(pump_until([&] {
        return merge_export->active() && contains(label_of(*merge_status), "exported to a new file");
    }));
    CHECK(read_file(selected_output_path) == "I like cats");

    merge_preview->value("I like dogs");
    merge_preview->do_callback();
    CHECK(conflict_ack->value() == 0);
    CHECK_FALSE(merge_export->active());
    conflict_ack->value(1);
    conflict_ack->do_callback();
    CHECK(merge_export->active());

    // The desktop export action offers only new-file creation. The injected
    // chooser keeps the test deterministic without opening a native dialog.
    CHECK(label_of(*compare_export) == "Export to a new file...");
    CHECK(label_of(*merge_export) == "Export to a new file...");
    CHECK(value_of(*base) == "I like cats");
    CHECK(value_of(*local) == "I like dogs");
    CHECK(value_of(*incoming) == "I like birds");
}
