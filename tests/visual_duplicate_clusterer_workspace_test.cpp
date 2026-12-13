// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/visual_duplicate_clusterer_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view wanted) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (label == wanted) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, wanted)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("Visual Duplicate Clusterer exposes bounded candidate review and uncertainty details") {
    Fl_Tabs parent_tabs(0, 0, 1280, 820);
    nudglet::desktop::VisualDuplicateClustererWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Choose images…"));
    CHECK(contains_label(*page, "Clear selection"));
    CHECK(contains_label(*page, "Find candidates"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Likely Hamming distance"));
    CHECK(contains_label(*page, "Uncertainty margin"));
    CHECK(contains_label(*page, "Pair comparison budget"));
    CHECK(contains_label(*page, "Likely clusters"));
    CHECK(contains_label(*page, "Candidate pairs"));
    CHECK(contains_label(*page, "Image inventory"));
}
