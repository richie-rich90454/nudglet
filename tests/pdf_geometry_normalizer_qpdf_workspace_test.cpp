// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pdf_geometry_normalizer_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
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

TEST_CASE("PDF Geometry Normalizer exposes bounded local inspection and an explicit reviewed save action") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::PdfGeometryNormalizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Facts manifest"));
    CHECK(contains_label(*page, "Plan preview"));
    CHECK(contains_label(*page, "Writer evidence"));
    CHECK(contains_label(*page, "Local PDF"));
    CHECK(contains_label(*page, "Open local PDF…"));
    CHECK(contains_label(*page, "Inspect PDF"));
    CHECK(contains_label(*page, "Save normalized copy…"));
    CHECK(contains_label(*page, "Local PDF review — transform summary"));
    CHECK(contains_label(*page, "Per-page geometry, findings, and qpdf support coverage"));
    CHECK(contains_label_fragment(*page, "regular local PDF (up to 128 MiB) with qpdf"));
    CHECK(contains_label_fragment(*page, "unsupported coverage are shown before saving"));
    CHECK(contains_label_fragment(*page, "preserve vector streams and embedded image samples without rasterization"));
    CHECK(contains_label_fragment(*page, "unsupported document structures fail closed"));
    CHECK(contains_label_fragment(*page, "caller-facts preview does not parse or write PDF bytes"));

    const auto* inspect = find_label(*page, "Inspect PDF");
    REQUIRE(inspect != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(inspect) != nullptr);
    CHECK_FALSE(inspect->active());

    const auto* save = find_label(*page, "Save normalized copy…");
    REQUIRE(save != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(save) != nullptr);
    CHECK_FALSE(save->active());

    const auto* open = find_label(*page, "Open local PDF…");
    REQUIRE(open != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(open) != nullptr);
    CHECK(open->active());
}

TEST_CASE("PDF Geometry Normalizer gates save-copy on reviewed inspection and discloses no-overwrite limits") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::PdfGeometryNormalizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label_fragment(*page, "unsupported coverage are shown before saving"));
    CHECK(contains_label_fragment(*page, "unsupported document structures fail closed"));
    CHECK(contains_label(*page, "No local PDF has been selected."));

    const auto* inspect = find_label(*page, "Inspect PDF");
    REQUIRE(inspect != nullptr);
    CHECK_FALSE(inspect->active());
    const auto* save = find_label(*page, "Save normalized copy…");
    REQUIRE(save != nullptr);
    CHECK_FALSE(save->active());
}

