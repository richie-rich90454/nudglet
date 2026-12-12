// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/scan_batch_deskewer_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Float_Input.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>
#include <vector>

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
            if (auto* match = find_labeled_widget<Widget>(*nested, fragment); match != nullptr)
                return match;
        }
    }
    return nullptr;
}

template <typename Widget>
Widget* find_tooltip_widget(Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        const char* tooltip = child->tooltip();
        if (tooltip != nullptr && std::string_view(tooltip).find(fragment) != std::string_view::npos) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_tooltip_widget<Widget>(*nested, fragment); match != nullptr)
                return match;
        }
    }
    return nullptr;
}

template <typename Widget>
void collect_widgets(Fl_Group& group, std::vector<Widget*>& widgets) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* widget = dynamic_cast<Widget*>(child); widget != nullptr)
            widgets.push_back(widget);
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr)
            collect_widgets(*nested, widgets);
    }
}

[[nodiscard]] Fl_Choice* choice_with_item(Fl_Group& group, std::string_view item) {
    std::vector<Fl_Choice*> choices;
    collect_widgets(group, choices);
    for (auto* choice : choices) {
        for (int index = 0; index < choice->size(); ++index) {
            const char* text = choice->text(index);
            if (text != nullptr && item == text) return choice;
        }
    }
    return nullptr;
}

[[nodiscard]] bool contains(std::string_view text, std::string_view fragment) {
    return text.find(fragment) != std::string_view::npos;
}

[[nodiscard]] std::string_view value_of(const Fl_Input& input) {
    return input.value() == nullptr ? std::string_view{} : std::string_view(input.value());
}

} // namespace

TEST_CASE("Scan Batch Deskewer exposes bounded local raster review and safe export gates") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::ScanBatchDeskewerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "Scan Batch Deskewer");

    auto* intro_box = find_labeled_widget<Fl_Box>(*page, "Review up to 64 local scanned pages");
    REQUIRE(intro_box != nullptr);
    const auto intro = label_of(*intro_box);
    CHECK(contains(intro, "up to 64 local scanned pages"));
    CHECK(contains(intro, "PNG, JPEG, BMP, TIFF and WebP"));
    CHECK(contains(intro, "frame one"));
    CHECK(contains(intro, "Export is new PPM previews only, not PDF"));

    auto* choose_pages = find_labeled_widget<Fl_Button>(*page, "Choose pages...");
    auto* remove_page = find_labeled_widget<Fl_Button>(*page, "Remove selected");
    auto* move_up = find_labeled_widget<Fl_Button>(*page, "Move up");
    auto* move_down = find_labeled_widget<Fl_Button>(*page, "Move down");
    auto* clear = find_labeled_widget<Fl_Button>(*page, "Clear all");
    auto* preview = find_labeled_widget<Fl_Button>(*page, "Analyze & preview");
    auto* output_folder = find_labeled_widget<Fl_Button>(*page, "Output folder...");
    auto* export_batch = find_labeled_widget<Fl_Button>(*page, "Export reviewed batch");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* mark_reviewed = find_labeled_widget<Fl_Button>(*page, "Mark reviewed");
    auto* accept_order = find_labeled_widget<Fl_Button>(*page, "Accept current order");
    auto* apply_suggestion = find_labeled_widget<Fl_Button>(*page, "Apply suggestion");
    REQUIRE(choose_pages != nullptr);
    REQUIRE(remove_page != nullptr);
    REQUIRE(move_up != nullptr);
    REQUIRE(move_down != nullptr);
    REQUIRE(clear != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(output_folder != nullptr);
    REQUIRE(export_batch != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(mark_reviewed != nullptr);
    REQUIRE(accept_order != nullptr);
    REQUIRE(apply_suggestion != nullptr);

    CHECK(choose_pages->active());
    CHECK_FALSE(remove_page->active());
    CHECK_FALSE(move_up->active());
    CHECK_FALSE(move_down->active());
    CHECK_FALSE(preview->active());
    CHECK(output_folder->active());
    CHECK_FALSE(export_batch->active());
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(mark_reviewed->active());
    CHECK_FALSE(accept_order->active());
    CHECK_FALSE(apply_suggestion->active());

    std::vector<Fl_Browser*> browsers;
    collect_widgets(*page, browsers);
    REQUIRE(browsers.size() == 2);
    CHECK(browsers[0]->size() == 0);
    CHECK(browsers[1]->size() == 0);

    auto* progress = find_labeled_widget<Fl_Progress>(*page, "");
    REQUIRE(progress != nullptr);
    CHECK(progress->minimum() == 0.0);
    CHECK(progress->maximum() == 100.0);
    CHECK(progress->value() == 0.0F);

    std::vector<Fl_Multiline_Output*> outputs;
    collect_widgets(*page, outputs);
    REQUIRE(outputs.size() == 2);
    auto* summary = outputs[0];
    auto* detail = outputs[1];
    CHECK(contains(summary->value(), "No pages analyzed"));
    CHECK(contains(summary->value(), "review each candidate page and the order"));
    CHECK(contains(detail->value(), "deskew confidence, boundary, foreground"));

    auto* preview_box = find_labeled_widget<Fl_Box>(*page, "Analyze the selected batch");
    REQUIRE(preview_box != nullptr);
    CHECK(contains(label_of(*preview_box), "preview pages"));
    auto* status = find_labeled_widget<Fl_Box>(*page, "Choose local raster images to begin");
    REQUIRE(status != nullptr);
    CHECK(contains(label_of(*status), "Source paths stay hidden"));

    auto* deskew = find_labeled_widget<Fl_Check_Button>(*page, "Deskew");
    auto* boundaries = find_labeled_widget<Fl_Check_Button>(*page, "Find boundaries");
    auto* crop = find_labeled_widget<Fl_Check_Button>(*page, "Crop bounds");
    auto* speckles = find_labeled_widget<Fl_Check_Button>(*page, "Remove speckles");
    auto* margins = find_labeled_widget<Fl_Check_Button>(*page, "Normalize margins");
    REQUIRE(deskew != nullptr);
    REQUIRE(boundaries != nullptr);
    REQUIRE(crop != nullptr);
    REQUIRE(speckles != nullptr);
    REQUIRE(margins != nullptr);
    CHECK(deskew->value() == 1);
    CHECK(boundaries->value() == 1);
    CHECK(crop->value() == 0);
    CHECK(speckles->value() == 0);
    CHECK(margins->value() == 0);

    auto* quarter_turn = choice_with_item(*page, "90° CW");
    auto* orientation = choice_with_item(*page, "Landscape");
    REQUIRE(quarter_turn != nullptr);
    REQUIRE(orientation != nullptr);
    CHECK(quarter_turn->value() == 0);
    CHECK(orientation->value() == 0);

    auto* prefix = find_tooltip_widget<Fl_Input>(*page, "Output file prefix");
    REQUIRE(prefix != nullptr);
    CHECK(value_of(*prefix) == "scan");
    CHECK(label_of(*export_batch) == "Export reviewed batch");

    std::vector<Fl_Float_Input*> numeric_settings;
    collect_widgets(*page, numeric_settings);
    REQUIRE(numeric_settings.size() == 4);
    CHECK(value_of(*numeric_settings[0]) == "7");
    CHECK(value_of(*numeric_settings[1]) == "0.20");
    CHECK(value_of(*numeric_settings[2]) == "0.00002");
    CHECK(value_of(*numeric_settings[3]) == "0.05");

    // A direct callback exercises the empty-batch guard without opening the
    // native multi-file chooser or starting a decoder worker.
    preview->do_callback();
    CHECK(contains(label_of(*status), "Choose between 1 and 64 source pages first"));
    CHECK_FALSE(cancel->active());
    CHECK(progress->value() == 0.0F);
    CHECK_FALSE(export_batch->active());

    // Adjustment controls remain user-editable before a batch is selected.
    // Their callbacks invalidate stale analysis when pages are present; here
    // they are checked as visible input affordances without manufacturing a
    // report or invoking any file dialog.
    deskew->value(0);
    deskew->do_callback();
    crop->value(1);
    crop->do_callback();
    numeric_settings[0]->value("4.5");
    numeric_settings[0]->do_callback();
    quarter_turn->value(2);
    quarter_turn->do_callback();
    orientation->value(2);
    orientation->do_callback();
    CHECK(deskew->value() == 0);
    CHECK(crop->value() == 1);
    CHECK(value_of(*numeric_settings[0]) == "4.5");
    CHECK(quarter_turn->value() == 2);
    CHECK(orientation->value() == 2);
    CHECK_FALSE(export_batch->active());
}
