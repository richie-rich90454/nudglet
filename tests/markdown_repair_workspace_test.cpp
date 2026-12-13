// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/markdown_repair_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Markdown Repair desktop workspace exposes bounded review and separate export actions") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::MarkdownRepairWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool open_source = false;
    bool build_preview = false;
    bool cancel = false;
    bool lint_only = false;
    bool export_new_file = false;
    bool source_never_replaced = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        open_source = open_source || label == "Open local Markdown…";
        build_preview = build_preview || label == "Build repair preview";
        cancel = cancel || label == "Cancel";
        lint_only = lint_only || label == "Lint only (no edits)";
        export_new_file = export_new_file || label == "Export preview as new file…";
        source_never_replaced = source_never_replaced ||
            label.find("The source file is never changed") != std::string_view::npos;
    }

    CHECK(open_source);
    CHECK(build_preview);
    CHECK(cancel);
    CHECK(lint_only);
    CHECK(export_new_file);
    CHECK(source_never_replaced);
}
