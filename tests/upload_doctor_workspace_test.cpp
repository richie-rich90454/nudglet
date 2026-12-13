// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/upload_doctor_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] std::string_view widget_label(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (widget_label(*child) == expected) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) return true;
    }
    return false;
}

[[nodiscard]] bool contains_label_fragment(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (widget_label(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label_fragment(*nested, expected)) return true;
    }
    return false;
}

[[nodiscard]] bool contains_choice_item(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (const auto* choice = dynamic_cast<const Fl_Choice*>(child); choice != nullptr) {
            for (int item = 0; item < choice->size(); ++item) {
                const char* text = choice->text(item);
                if (text != nullptr && expected == text) return true;
            }
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_choice_item(*nested, expected)) return true;
    }
    return false;
}

[[nodiscard]] const Fl_Widget* find_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (widget_label(*child) == expected) return child;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_label(*nested, expected); found != nullptr) return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Upload Doctor workspace exposes caller evidence, profile review, and candidate limits") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::UploadDoctorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Open profile & evidence manifest…"));
    CHECK(contains_label(*page, "Choose local file…"));
    CHECK(contains_label(*page, "Evaluate profile"));
    CHECK(contains_label(*page, "Save selected verified copy…"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Clear"));
    CHECK(contains_label(*page, "Upload profile & optional caller evidence (JSON)"));
    CHECK(contains_label(*page, "No local file selected; manifest caller facts will be used."));
    CHECK(contains_label(*page, "Readiness is evaluated against observations from the selected local file or facts supplied by the caller."));
    CHECK(contains_label(*page, "Issues / evidence / candidates"));
    CHECK(contains_label_fragment(*page, "32 MiB maximum"));
    CHECK(contains_label_fragment(*page, "cryptographic signatures"));
    CHECK(contains_label_fragment(*page, "byte-for-byte extension copies"));
    CHECK(contains_label_fragment(*page, "complete checks against this profile"));

    CHECK(contains_choice_item(*page, "Issues"));
    CHECK(contains_choice_item(*page, "Evidence coverage"));
    CHECK(contains_choice_item(*page, "Correction candidates"));

    const auto* cancel = find_label(*page, "Cancel");
    REQUIRE(cancel != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(cancel) != nullptr);
    CHECK_FALSE(cancel->active());

    const auto* save_copy = find_label(*page, "Save selected verified copy…");
    REQUIRE(save_copy != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(save_copy) != nullptr);
    CHECK_FALSE(save_copy->active());
}
