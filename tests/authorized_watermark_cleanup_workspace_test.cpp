// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/authorized_watermark_cleanup_workspace.h"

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

TEST_CASE("Authorized Watermark Cleanup desktop workspace requires permission and manual review") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::AuthorizedWatermarkCleanupWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Choose source PNG"));
    CHECK(contains_label(*page, "Load drawing canvas"));
    CHECK(contains_label(*page, "I own this image or have permission"));
    CHECK(contains_label(*page, "Reconstruct and preview"));
    CHECK(contains_label(*page, "Save both new PNGs"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Clear mask"));
    CHECK(contains_label(*page, "Edit mask"));
    CHECK(contains_label(*page, "cannot recover original pixels"));
    CHECK(contains_label(*page, "Invisible provenance and ownership information are not removed"));
    CHECK(contains_label(*page, "existing files are never replaced"));
}
