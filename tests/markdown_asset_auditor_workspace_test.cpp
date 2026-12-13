// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/markdown_asset_auditor_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Markdown Asset Auditor desktop workspace exposes local read-only review controls") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::MarkdownAssetAuditorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    bool choose_folder = false;
    bool audit_folder = false;
    bool cancel = false;
    bool coverage = false;
    bool read_only = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        choose_folder = choose_folder || label == "Choose project folder…";
        audit_folder = audit_folder || label == "Audit folder";
        cancel = cancel || label == "Cancel";
        coverage = coverage || label == "Scan summary and coverage";
        read_only = read_only ||
            label.find("The audit is read-only and makes no network requests") != std::string_view::npos;
    }

    CHECK(choose_folder);
    CHECK(audit_folder);
    CHECK(cancel);
    CHECK(coverage);
    CHECK(read_only);
}
