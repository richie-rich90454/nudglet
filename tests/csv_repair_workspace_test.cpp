// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/csv_repair_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view wanted, bool exact = true) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (exact ? label == wanted : label.find(wanted) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, wanted, exact)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("CSV Repair desktop workspace exposes bounded review and separate output actions") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::CsvRepairWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Open CSV…"));
    CHECK(contains_label(*page, "Clear source"));
    CHECK(contains_label(*page, "Build preview"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Copy preview"));
    CHECK(contains_label(*page, "Export as new file…"));
    CHECK(contains_label(*page, "Settings:"));
    CHECK(contains_label(*page, "Rows and preview"));
    CHECK(contains_label(*page, "Findings and validation"));
    // This disclosure is the tail of the intro sentence, so match it as a fragment.
    CHECK(contains_label(*page, "The source file is never changed", false));
}
