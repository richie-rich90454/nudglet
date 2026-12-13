// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/citation_doi_auditor_workspace.h"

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
        if (label == wanted || label.find(wanted) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, wanted)) {
            return true;
        }
    }
    return false;
}

} // namespace

TEST_CASE("Citation & DOI Auditor desktop workspace exposes local review and opt-in target checks") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::CitationDoiAuditorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Citation & DOI Auditor"));
    CHECK(contains_label(*page, "Open text"));
    CHECK(contains_label(*page, "Audit locally"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Source text — edited locally"));
    CHECK(contains_label(*page, "Findings — select to review source context"));
    CHECK(contains_label(*page, "Optional online checks"));
    CHECK(contains_label(*page, "Extracted DOI and URL targets"));
    CHECK(contains_label(*page, "Exact values selected for this request"));
    CHECK(contains_label(*page, "I reviewed the selected values and explicitly consent to send them."));
    CHECK(contains_label(*page, "Check selected online"));
    CHECK(contains_label(*page, "does not fully parse BibTeX, LaTeX, CSL"));
    CHECK(contains_label(*page, "Findings are suggestions, never invented references."));
}
