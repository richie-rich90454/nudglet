// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/text_diagnostics_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Text Cleanup desktop page exposes a bounded, reviewable cleanup preview") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::TextDiagnosticsWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 3);
    Fl_Group* cleanup_page = nullptr;
    for (int index = 0; index < parent_tabs.children(); ++index) {
        auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(index));
        if (page != nullptr && page->label() != nullptr &&
            std::string_view(page->label()) == "Text Cleanup") {
            cleanup_page = page;
            break;
        }
    }
    REQUIRE(cleanup_page != nullptr);

    bool source_unchanged = false;
    bool bounded_input = false;
    bool open_local_text = false;
    bool build_preview = false;
    bool cancel = false;
    bool join_wrapped_lines = false;
    bool remove_duplicate_lines = false;
    bool remove_copy_artifacts = false;
    bool quote_style = false;
    bool editable_preview = false;
    bool apply_preview = false;
    bool copy_preview = false;
    for (int index = 0; index < cleanup_page->children(); ++index) {
        const Fl_Widget* child = cleanup_page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        source_unchanged = source_unchanged ||
            label.find("Original text — unchanged unless you explicitly use the preview") !=
                std::string_view::npos;
        bounded_input = bounded_input || label.find("1 MiB") != std::string_view::npos;
        open_local_text = open_local_text || label == "Open local text file...";
        build_preview = build_preview || label == "Build cleanup preview";
        cancel = cancel || label == "Cancel";
        join_wrapped_lines = join_wrapped_lines || label == "Join wrapped paragraph lines";
        remove_duplicate_lines = remove_duplicate_lines ||
            label == "Remove adjacent duplicate lines";
        remove_copy_artifacts = remove_copy_artifacts ||
            label == "Remove copied formatting artifacts";
        quote_style = quote_style || label == "Quote style";
        editable_preview = editable_preview || label == "Editable cleanup preview";
        apply_preview = apply_preview || label == "Use preview in input";
        copy_preview = copy_preview || label == "Copy preview";
    }

    CHECK(source_unchanged);
    CHECK(bounded_input);
    CHECK(open_local_text);
    CHECK(build_preview);
    CHECK(cancel);
    CHECK(join_wrapped_lines);
    CHECK(remove_duplicate_lines);
    CHECK(remove_copy_artifacts);
    CHECK(quote_style);
    CHECK(editable_preview);
    CHECK(apply_preview);
    CHECK(copy_preview);
}
