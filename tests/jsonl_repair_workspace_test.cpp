// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/jsonl_repair_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("JSONL Repair desktop workspace separates inspection, candidate selection, and output") {
    Fl_Tabs parent_tabs(0, 0, 1200, 900);
    nudglet::desktop::JsonlRepairWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool open_source = false;
    bool inspect = false;
    bool cancel = false;
    bool candidate_selection = false;
    bool build_preview = false;
    bool copy_preview = false;
    bool export_new_file = false;
    bool source_preserved = false;
    bool line_details = false;
    bool escaped_preview = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        open_source = open_source || label == "Open local file…";
        inspect = inspect || label == "Inspect records";
        cancel = cancel || label == "Cancel";
        candidate_selection = candidate_selection ||
            label == "Use this conservative candidate in the preview";
        build_preview = build_preview || label == "Build repaired preview";
        copy_preview = copy_preview || label == "Copy repaired preview";
        export_new_file = export_new_file || label == "Save as new file…";
        source_preserved = source_preserved ||
            label.find("Valid records can be retained") != std::string_view::npos;
        line_details = line_details || label == "Selected record and line findings";
        escaped_preview = escaped_preview || label == "Repaired preview (escaped display)";
    }

    CHECK(open_source);
    CHECK(inspect);
    CHECK(cancel);
    CHECK(candidate_selection);
    CHECK(build_preview);
    CHECK(copy_preview);
    CHECK(export_new_file);
    CHECK(source_preserved);
    CHECK(line_details);
    CHECK(escaped_preview);
}
