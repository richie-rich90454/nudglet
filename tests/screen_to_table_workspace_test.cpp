// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/screen_to_table_workspace.h"

#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Widget>
Widget* find_labeled_widget(Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child).find(fragment) != std::string_view::npos) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_labeled_widget<Widget>(*nested, fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

[[nodiscard]] bool contains(std::string_view text, std::string_view fragment) {
    return text.find(fragment) != std::string_view::npos;
}

} // namespace

TEST_CASE("Screen-to-Table workspace starts with local-only defaults and gated controls") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::ScreenToTableWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "Screen-to-Table");

    auto* status = find_labeled_widget<Fl_Box>(*page, "Managed OCR packs are unavailable");
    REQUIRE(status != nullptr);
    CHECK(contains(label_of(*status), "choose a local tessdata folder instead"));

    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* use_pack = find_labeled_widget<Fl_Button>(*page, "Use selected pack");
    auto* apply_edit = find_labeled_widget<Fl_Button>(*page, "Apply cell edit");
    auto* save = find_labeled_widget<Fl_Button>(*page, "Save new file");
    auto* header = find_labeled_widget<Fl_Choice>(*page, "Header row");
    REQUIRE(cancel != nullptr);
    REQUIRE(use_pack != nullptr);
    REQUIRE(apply_edit != nullptr);
    REQUIRE(save != nullptr);
    REQUIRE(header != nullptr);
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(use_pack->active());
    CHECK_FALSE(apply_edit->active());
    CHECK_FALSE(header->active());
    // The export action is named for new-file creation, never overwriting an existing file.
    CHECK(contains(label_of(*save), "Save new file"));

    auto* languages = find_labeled_widget<Fl_Input>(*page, "Languages");
    REQUIRE(languages != nullptr);
    CHECK(std::string_view(languages->value()) == "eng");

    // Review and export fields are read-only surfaces.
    int read_only_inputs = 0;
    for (int index = 0; index < page->children(); ++index) {
        if (auto* input = dynamic_cast<Fl_Multiline_Input*>(page->child(index)); input != nullptr &&
            input->readonly() != 0) {
            ++read_only_inputs;
        }
    }
    CHECK(read_only_inputs >= 1);
}

TEST_CASE("Screen-to-Table workspace reports missing prerequisites without opening dialogs") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::ScreenToTableWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Managed OCR packs are unavailable");
    auto* use_full = find_labeled_widget<Fl_Button>(*page, "Use full image");
    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Analyze crop");
    auto* enable_ocr = find_labeled_widget<Fl_Button>(*page, "Enable local OCR");
    REQUIRE(status != nullptr);
    REQUIRE(use_full != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(enable_ocr != nullptr);

    use_full->do_callback();
    CHECK(contains(label_of(*status), "Choose an image before selecting its crop."));

    analyze->do_callback();
    CHECK(contains(label_of(*status), "Choose a screenshot first."));

    enable_ocr->do_callback();
    CHECK(contains(label_of(*status), "Choose a local tessdata folder before enabling OCR."));
}
