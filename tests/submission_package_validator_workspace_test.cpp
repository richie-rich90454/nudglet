// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/submission_package_validator_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (label.find(fragment) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, fragment)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("Submission Package Validator workspace discloses read-only coverage and PDF provider limits") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::SubmissionPackageValidatorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(contains_label(*page, "scan is read-only"));
    CHECK(contains_label(*page, "qpdf structure inspection"));
    CHECK(contains_label(*page, "bounded decoded-content and page-tree checks for embedded PDF attachments"));
    CHECK(contains_label(*page, "Choose PDF password file..."));
    CHECK(contains_label(*page, "No report yet. The selected package will remain untouched."));
}

