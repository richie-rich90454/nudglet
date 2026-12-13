// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pdf_geometry_normalizer_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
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

struct WidgetCounts {
    int editable_inputs{};
    int read_only_outputs{};
};

void count_editors(const Fl_Group& group, WidgetCounts& counts) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (dynamic_cast<const Fl_Multiline_Output*>(child) != nullptr) {
            ++counts.read_only_outputs;
        } else if (dynamic_cast<const Fl_Multiline_Input*>(child) != nullptr) {
            ++counts.editable_inputs;
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            count_editors(*nested, counts);
        }
    }
}

} // namespace

TEST_CASE("PDF Geometry Normalizer workspace separates caller facts, plan, and writer evidence") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::PdfGeometryNormalizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Facts manifest"));
    CHECK(contains_label(*page, "Plan preview"));
    CHECK(contains_label(*page, "Writer evidence"));
    CHECK(contains_label(*page, "Open facts manifest…"));
    CHECK(contains_label(*page, "Plan transform"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Check supplied evidence"));
    CHECK(contains_label(*page, "Transform summary — plan only"));
    CHECK(contains_label(*page, "Per-page transform preview, findings, and unsupported coverage"));
    CHECK(contains_label_fragment(*page, "facts supplied by you or a configured PDF provider"));
    CHECK(contains_label_fragment(*page, "does not parse or write PDF bytes"));
    CHECK(contains_label_fragment(*page, "Every page box, rotation, UserUnit, and source digest below is caller-supplied"));
    CHECK(contains_label_fragment(*page, "All fields are caller attestations or reopened facts"));

    WidgetCounts counts;
    count_editors(*page, counts);
    CHECK(counts.editable_inputs == 2);
    CHECK(counts.read_only_outputs == 5);

    const auto* cancel = find_label(*page, "Cancel");
    REQUIRE(cancel != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(cancel) != nullptr);
    CHECK_FALSE(cancel->active());

    const auto* verify = find_label(*page, "Check supplied evidence");
    REQUIRE(verify != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(verify) != nullptr);
    CHECK_FALSE(verify->active());
}
