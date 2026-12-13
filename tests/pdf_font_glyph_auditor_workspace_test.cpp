// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pdf_font_glyph_auditor_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child) == expected) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) return true;
    }
    return false;
}

[[nodiscard]] bool contains_label_fragment(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label_fragment(*nested, expected)) return true;
    }
    return false;
}

[[nodiscard]] const Fl_Widget* find_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child) == expected) return child;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_label(*nested, expected); found != nullptr) return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("PDF Font & Glyph Auditor workspace exposes bounded read-only font evidence and honest limits") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::PdfFontGlyphAuditorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Choose local PDF…"));
    CHECK(contains_label(*page, "Inspect fonts"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Copy summary"));
    CHECK(contains_label(*page, "Review summary and coverage limits"));
    CHECK(contains_label(*page, "Font resource uses"));
    CHECK(contains_label(*page, "Findings and coverage notes"));
    CHECK(contains_label_fragment(*page, "never rewrites the selected PDF"));
    CHECK(contains_label_fragment(*page, "glyph coverage and text extraction are unavailable"));

    int read_only_outputs = 0;
    for (int index = 0; index < page->children(); ++index) {
        if (dynamic_cast<const Fl_Multiline_Output*>(page->child(index)) != nullptr) {
            ++read_only_outputs;
        }
    }
    CHECK(read_only_outputs == 3);

    const auto* cancel = find_label(*page, "Cancel");
    REQUIRE(cancel != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(cancel) != nullptr);
    CHECK_FALSE(cancel->active());
}
