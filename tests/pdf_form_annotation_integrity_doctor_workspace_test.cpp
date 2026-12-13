// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pdf_form_annotation_integrity_doctor_workspace.h"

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
        if (label == expected) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, expected)) return true;
    }
    return false;
}

} // namespace

TEST_CASE("PDF Form and Annotation Integrity Doctor exposes bounded read-only review coverage") {
    Fl_Tabs parent_tabs(0, 0, 1280, 860);
    nudglet::desktop::PdfFormAnnotationIntegrityDoctorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "PDF Form & Annotation Integrity Doctor"));
    CHECK(contains_label(*page, "Read-only qpdf review of AcroForm fields, widget appearances, annotations, links, and action structure. Values and action payloads are never displayed."));
    CHECK(contains_label(*page, "Choose PDF…"));
    CHECK(contains_label(*page, "Inspect forms"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Coverage"));
    CHECK(contains_label(*page, "Findings"));
    CHECK(contains_label(*page, "Form fields"));
    CHECK(contains_label(*page, "Annotations"));
    CHECK(contains_label(*page, "Field values and names are omitted. Select a row to review type, required state, value status, widgets, and duplicate-name grouping."));
    CHECK(contains_label(*page, "Select an annotation to inspect flags, appearance status, and whitelisted action types. Targets and payloads are never shown."));
}
