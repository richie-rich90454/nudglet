// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/true_pdf_redaction_workspace.h"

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

TEST_CASE("True PDF Redaction exposes staged selection, attestation review, and safe-save controls") {
    Fl_Tabs parent_tabs(0, 0, 1280, 920);
    nudglet::desktop::TruePdfRedactionWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "True PDF Redaction"));
    CHECK(contains_label(*page, "Uses a reviewed JSON manifest with an isolated-worker source-page preview. Page review does not edit selections or replace manifest review. The source stays unchanged."));
    CHECK(contains_label(*page, "Choose source PDF…"));
    CHECK(contains_label(*page, "Choose manifest…"));
    CHECK(contains_label(*page, "Choose PDFium worker…"));
    CHECK(contains_label(*page, "Choose password file…"));
    CHECK(contains_label(*page, "Preflight source & manifest"));
    CHECK(contains_label(*page, "Redact & verify"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Selections"));
    CHECK(contains_label(*page, "Visual page review"));
    CHECK(contains_label(*page, "Previous"));
    CHECK(contains_label(*page, "Next"));
    CHECK(contains_label(*page, "Show source page"));
    CHECK(contains_label(*page, "Review one source page rendered by the separately installed PDFium worker. A selected image-region manifest entry is outlined for reference only; this view does not edit selection coordinates, establish selector evidence, or perform OCR."));
    CHECK(contains_label(*page, "Source coverage"));
    CHECK(contains_label(*page, "Verification review"));
    CHECK(contains_label(*page, "The manifest defines exact target literals and regions. Review it and the source yourself; values are masked here. Page previews are contextual, region outlines are reference-only, and evidence IDs do not prove selection. Matching occurs during Redact & verify."));
    CHECK(contains_label(*page, "Choose new output…"));
    CHECK(contains_label(*page, "Save verified new PDF"));
    CHECK(contains_label(*page, "I reviewed the verification report and limitations before saving this new PDF"));
}
