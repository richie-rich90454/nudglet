// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/text_diagnostics_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <string>
#include <string_view>
#include <thread>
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
            if (auto* match = find_labeled_widget<Widget>(*nested, fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

void collect_multiline_inputs(Fl_Group& group, std::vector<Fl_Multiline_Input*>& inputs) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* input = dynamic_cast<Fl_Multiline_Input*>(child); input != nullptr) {
            inputs.push_back(input);
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            collect_multiline_inputs(*nested, inputs);
        }
    }
}

[[nodiscard]] std::vector<Fl_Multiline_Input*> editable_inputs(Fl_Group& group) {
    std::vector<Fl_Multiline_Input*> all;
    collect_multiline_inputs(group, all);
    std::vector<Fl_Multiline_Input*> editable;
    for (auto* input : all) {
        if (input->readonly() == 0) editable.push_back(input);
    }
    return editable;
}

[[nodiscard]] std::string value_of(const Fl_Multiline_Input& input) {
    return input.value() == nullptr ? std::string{} : std::string(input.value());
}

[[nodiscard]] bool contains(std::string_view text, std::string_view fragment) {
    return text.find(fragment) != std::string_view::npos;
}

template <typename Predicate>
[[nodiscard]] bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        Fl::wait(0.01);
        if (predicate()) return true;
        // Keep the worker and the FLTK timeout loop cooperative on backends
        // where wait() returns immediately while no window is shown.
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

} // namespace

TEST_CASE("Text diagnostics workspace builds three local review pages with gated actions") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::TextDiagnosticsWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 3);
    auto* unicode_page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    auto* cleanup_page = dynamic_cast<Fl_Group*>(parent_tabs.child(1));
    auto* rewrite_page = dynamic_cast<Fl_Group*>(parent_tabs.child(2));
    REQUIRE(unicode_page != nullptr);
    REQUIRE(cleanup_page != nullptr);
    REQUIRE(rewrite_page != nullptr);
    CHECK(label_of(*unicode_page) == "Unicode Detective");
    CHECK(label_of(*cleanup_page) == "Text Cleanup");
    CHECK(label_of(*rewrite_page) == "Natural Rewrite");

    auto* unicode_analyze = find_labeled_widget<Fl_Button>(*unicode_page, "Inspect Unicode");
    auto* unicode_cancel = find_labeled_widget<Fl_Button>(*unicode_page, "Cancel");
    auto* unicode_copy = find_labeled_widget<Fl_Button>(*unicode_page, "Copy report");
    REQUIRE(unicode_analyze != nullptr);
    REQUIRE(unicode_cancel != nullptr);
    REQUIRE(unicode_copy != nullptr);
    CHECK(unicode_cancel->active() == false);
    CHECK(unicode_copy->active() == false);

    auto* cleanup_analyze = find_labeled_widget<Fl_Button>(*cleanup_page, "Build cleanup preview");
    auto* cleanup_apply = find_labeled_widget<Fl_Button>(*cleanup_page, "Use preview in input");
    auto* cleanup_copy = find_labeled_widget<Fl_Button>(*cleanup_page, "Copy preview");
    REQUIRE(cleanup_analyze != nullptr);
    REQUIRE(cleanup_apply != nullptr);
    REQUIRE(cleanup_copy != nullptr);
    CHECK(cleanup_apply->active() == false);
    CHECK(cleanup_copy->active() == false);

    auto* rewrite_analyze = find_labeled_widget<Fl_Button>(*rewrite_page, "Analyze writing");
    auto* rewrite_apply = find_labeled_widget<Fl_Button>(*rewrite_page, "Use suggested draft in input");
    auto* rewrite_copy = find_labeled_widget<Fl_Button>(*rewrite_page, "Copy analysis report");
    REQUIRE(rewrite_analyze != nullptr);
    REQUIRE(rewrite_apply != nullptr);
    REQUIRE(rewrite_copy != nullptr);
    CHECK(rewrite_apply->active() == false);
    CHECK(rewrite_copy->active() == false);

    // Privacy copy: input is local-only, read-only for inspection, and no AI provider is wired.
    CHECK(find_labeled_widget<Fl_Widget>(*unicode_page, "never changed or sent anywhere") != nullptr);
    CHECK(find_labeled_widget<Fl_Widget>(*rewrite_page, "Optional AI rewriting is disabled") != nullptr);
    CHECK(find_labeled_widget<Fl_Widget>(*rewrite_page, "no provider, credential, network request") != nullptr);
}

TEST_CASE("Text diagnostics workspace inspects pasted text without mutating it") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::TextDiagnosticsWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Inspect Unicode");
    auto* copy = find_labeled_widget<Fl_Button>(*page, "Copy report");
    REQUIRE(status != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(copy != nullptr);

    const auto editable = editable_inputs(*page);
    REQUIRE(editable.size() == 1);
    auto* source = editable.front();

    analyze->do_callback();
    CHECK(contains(label_of(*status), "Enter or open text before starting the local analysis."));

    // A decomposed combining sequence is never NFC-normalized in place.
    const std::string original = "Cafe\x65\xCC\x81 local text";
    source->value(original.c_str());
    analyze->do_callback();
    REQUIRE(pump_until([&] { return analyze->active() && copy->active(); }));
    CHECK(value_of(*source) == original);

    std::vector<Fl_Multiline_Input*> inputs;
    collect_multiline_inputs(*page, inputs);
    REQUIRE(inputs.size() == 2);
    auto* report = inputs.back();
    CHECK(contains(value_of(*report), "NFC normalized: no"));
    CHECK(contains(value_of(*report), "Findings show offsets and Unicode metadata only"));
    CHECK_FALSE(contains(value_of(*report), original));
}

TEST_CASE("Text diagnostics cleanup preview requires explicit application") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::TextDiagnosticsWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(1));
    REQUIRE(page != nullptr);

    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Build cleanup preview");
    auto* apply = find_labeled_widget<Fl_Button>(*page, "Use preview in input");
    auto* status = find_labeled_widget<Fl_Box>(*page, "Ready.");
    REQUIRE(analyze != nullptr);
    REQUIRE(apply != nullptr);
    REQUIRE(status != nullptr);

    const auto editable = editable_inputs(*page);
    REQUIRE(editable.size() == 2);
    auto* source = editable[0];
    auto* preview = editable[1];

    source->value("alpha\nalpha\ntrailing spaces   ");
    analyze->do_callback();
    REQUIRE(pump_until([&] { return analyze->active() && apply->active(); }));
    CHECK(contains(label_of(*status), "Preview ready:"));
    const std::string generated = value_of(*preview);
    CHECK(contains(generated, "alpha"));
    CHECK(value_of(*source) == "alpha\nalpha\ntrailing spaces   ");

    preview->value("reviewed replacement");
    apply->do_callback();
    CHECK(value_of(*source) == "reviewed replacement");
    CHECK_FALSE(apply->active());
    CHECK(contains(label_of(*status), "Preview applied to the input by your request."));
}

TEST_CASE("Text diagnostics writing analysis stays advisory") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::TextDiagnosticsWorkspace workspace(parent_tabs);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(2));
    REQUIRE(page != nullptr);

    auto* analyze = find_labeled_widget<Fl_Button>(*page, "Analyze writing");
    auto* copy = find_labeled_widget<Fl_Button>(*page, "Copy analysis report");
    REQUIRE(analyze != nullptr);
    REQUIRE(copy != nullptr);

    const auto editable = editable_inputs(*page);
    REQUIRE(editable.size() == 2);
    auto* source = editable[0];
    const std::string original =
        "This sentence is short. This sentence is short. This sentence is short.";
    source->value(original.c_str());
    analyze->do_callback();
    REQUIRE(pump_until([&] { return analyze->active() && copy->active(); }));
    CHECK(value_of(*source) == original);

    std::vector<Fl_Multiline_Input*> inputs;
    collect_multiline_inputs(*page, inputs);
    REQUIRE(inputs.size() == 3);
    auto* report = inputs[1];
    CHECK(contains(value_of(*report), "Deterministic local analysis"));
    CHECK(contains(value_of(*report), "Words:"));
    CHECK(contains(value_of(*report), "Sentences:"));
    CHECK(contains(value_of(*report), "Suggestions are advisory"));
}
