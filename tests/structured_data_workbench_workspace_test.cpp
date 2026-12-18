// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/structured_data_workbench_workspace.h"

#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Structured Data Workbench desktop exposes bounded local parsing and guarded output controls") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::StructuredDataWorkbenchWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool format_choice = false;
    int format_options = 0;
    bool primary_editor = false;
    bool comparison_editor = false;
    bool inspect = false;
    bool cancel = false;
    bool copy = false;
    bool export_new = false;
    bool preservation = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        format_choice = format_choice || label == "Format";
        if (label == "Format") {
            const auto* choice = dynamic_cast<const Fl_Choice*>(child);
            REQUIRE(choice != nullptr);
            // Fl_Choice::size() counts FLTK's terminating null menu item, so only
            // entries with a non-null text are actual selectable formats.
            format_options = 0;
            for (int item = 0; item < choice->size(); ++item) {
                if (choice->text(item) != nullptr) ++format_options;
            }
        }
        primary_editor = primary_editor || label == "Primary document";
        comparison_editor = comparison_editor || label == "Comparison document";
        inspect = inspect || label == "Inspect / format";
        cancel = cancel || label == "Cancel";
        copy = copy || label == "Copy canonical output";
        export_new = export_new || label == "Save as new file…";
        preservation = preservation ||
            label.find("source files are never edited") != std::string_view::npos;
        if (label.find("Canonical formatting may normalize syntax or omit comments") != std::string_view::npos) {
            preservation = true;
        }
    }

    CHECK(format_choice);
    CHECK(format_options == 5);
    CHECK(primary_editor);
    CHECK(comparison_editor);
    CHECK(inspect);
    CHECK(cancel);
    CHECK(copy);
    CHECK(export_new);
    CHECK(preservation);
}
