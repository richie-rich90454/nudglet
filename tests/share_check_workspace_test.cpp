// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/share_check_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (label == expected || label.find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, expected)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("Share Check desktop workspace presents local analysis, review, coverage, and category-only export") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::ShareCheckWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Choose PDFs and images"));
    CHECK(contains_label(*page, "Include optional local OCR"));
    CHECK(contains_label(*page, "Include local face counts"));
    CHECK(contains_label(*page, "Cascade model"));
    CHECK(contains_label(*page, "Model…"));
    CHECK(contains_label(*page, "Analyze selected files"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Apply disposition"));
    CHECK(contains_label(*page, "Export category-only report"));
    CHECK(contains_label(*page, "Review findings"));
    CHECK(contains_label(*page, "Coverage"));
    CHECK(contains_label(*page, "Sensitive values stay local"));
    CHECK(contains_label(*page, "A missing report is not a clear result"));
}
