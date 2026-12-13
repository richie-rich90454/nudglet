// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/audio_transcriber_workspace.h"

#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Audio Transcriber desktop exposes opt-in local acoustic speaker labels") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::AudioTranscriberWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    const Fl_Check_Button* diarization = nullptr;
    bool local_only_disclosure = false;
    bool approximate_grouping_disclosure = false;
    for (int index = 0; index < page->children(); ++index) {
        const Fl_Widget* child = page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        if (const auto* check = dynamic_cast<const Fl_Check_Button*>(child); check != nullptr) {
            diarization = check;
        }
        local_only_disclosure = local_only_disclosure ||
            label.find("no external provider or network requests") != std::string_view::npos;
        approximate_grouping_disclosure = approximate_grouping_disclosure ||
            label.find("approximate segment-level groupings from local acoustic features, not identity") !=
                std::string_view::npos;
    }

    REQUIRE(diarization != nullptr);
    CHECK(std::string_view(diarization->label()).find("local speaker labels") != std::string_view::npos);
    CHECK(diarization->value() == 0);
    CHECK(local_only_disclosure);
    CHECK(approximate_grouping_disclosure);
}
