// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/exif_timestamp_corrector_workspace.h"

#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Widget>
Widget* find_labeled_widget(Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child) == expected) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_labeled_widget<Widget>(*nested, expected); match != nullptr) return match;
        }
    }
    return nullptr;
}

[[nodiscard]] bool contains_label_fragment(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label_fragment(*nested, expected)) return true;
    }
    return false;
}

void collect_settings_inputs(Fl_Group& group, std::vector<Fl_Input*>& inputs) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* input = dynamic_cast<Fl_Input*>(child); input != nullptr &&
            dynamic_cast<Fl_Multiline_Input*>(input) == nullptr) {
            inputs.push_back(input);
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr)
            collect_settings_inputs(*nested, inputs);
    }
}

[[nodiscard]] std::string_view value_of(const Fl_Input& input) {
    return input.value() == nullptr ? std::string_view{} : std::string_view(input.value());
}

} // namespace

TEST_CASE("EXIF corrector exposes explicit timezone, DST, drift, and date controls") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::ExifTimestampCorrectorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "EXIF Timestamp & Timezone Corrector");
    CHECK(contains_label_fragment(*page, "all DST adjustments are manual"));
    CHECK(contains_label_fragment(*page, "no regional rules are inferred"));
    CHECK(contains_label_fragment(*page, "Originals stay read-only"));

    std::vector<Fl_Input*> inputs;
    collect_settings_inputs(*page, inputs);
    REQUIRE(inputs.size() == 8);
    std::sort(inputs.begin(), inputs.end(), [](const Fl_Input* left, const Fl_Input* right) {
        return std::pair{left->y(), left->x()} < std::pair{right->y(), right->x()};
    });

    // The four fields on each row are ordered as labeled in the workspace: source/target
    // offsets and DST adjustments, then drift/correction/date values and one disabled field.
    const std::array<std::string_view, 8> requested_values{
        "-300", "330", "60", "30", "45", "-90", "2", ""};
    for (std::size_t index = 0; index < requested_values.size() - 1U; ++index) {
        inputs[index]->value(std::string(requested_values[index]).c_str());
        inputs[index]->do_callback();
        CHECK(value_of(*inputs[index]) == requested_values[index]);
    }
    CHECK_FALSE(inputs.back()->active());

    auto* choose_images = find_labeled_widget<Fl_Button>(*page, "Choose images and queue...");
    auto* choose_output = find_labeled_widget<Fl_Button>(*page, "Choose output folder...");
    auto* preview = find_labeled_widget<Fl_Button>(*page, "Preview corrections");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* write_batch = find_labeled_widget<Fl_Button>(*page, "Write corrected batch");
    auto* undo_selected = find_labeled_widget<Fl_Button>(*page, "Undo selected to new copy");
    REQUIRE(choose_images != nullptr);
    REQUIRE(choose_output != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(write_batch != nullptr);
    REQUIRE(undo_selected != nullptr);
    CHECK(choose_images->active());
    CHECK(choose_output->active());
    CHECK(preview->active());
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(write_batch->active());
    CHECK_FALSE(undo_selected->active());
    CHECK(contains_label_fragment(*page, "Correction settings changed. Preview again before writing or undoing."));

    // Do not open native file or folder dialogs in this headless workflow test. With no
    // queued input and no selected output directory, preview must stop before any file I/O.
    preview->do_callback();
    auto* status = find_labeled_widget<Fl_Box>(*page,
        "Queue at least one supported local image before previewing.");
    REQUIRE(status != nullptr);
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(write_batch->active());
    CHECK_FALSE(undo_selected->active());
    CHECK(contains_label_fragment(*page, "No images have been read"));
    CHECK(contains_label_fragment(*page, "Per-image results and reversible EXIF change records"));
}

