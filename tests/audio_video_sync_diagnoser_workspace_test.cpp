// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/audio_video_sync_diagnoser_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

TEST_CASE("Audio/video sync desktop exposes bounded media event matching and evidence limitations") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::AudioVideoSyncDiagnoserWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    Fl_Tabs* views = nullptr;
    for (int index = 0; index < page->children(); ++index) {
        if (auto* tabs = dynamic_cast<Fl_Tabs*>(page->child(index)); tabs != nullptr) {
            views = tabs;
            break;
        }
    }
    REQUIRE(views != nullptr);

    Fl_Group* media_page = nullptr;
    Fl_Group* matches_page = nullptr;
    for (int index = 0; index < views->children(); ++index) {
        auto* tab = dynamic_cast<Fl_Group*>(views->child(index));
        if (tab == nullptr || tab->label() == nullptr) continue;
        if (std::string_view(tab->label()) == "Media Files") media_page = tab;
        if (std::string_view(tab->label()) == "Event Matches") matches_page = tab;
    }
    REQUIRE(media_page != nullptr);
    REQUIRE(matches_page != nullptr);

    bool audio_picker = false;
    bool video_picker = false;
    bool analyze_media = false;
    bool bounded_sampling_disclosure = false;
    bool match_quality_disclosure = false;
    bool false_match_disclosure = false;
    for (int index = 0; index < media_page->children(); ++index) {
        const auto* child = media_page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        audio_picker = audio_picker || label == "Choose audio file";
        video_picker = video_picker || label == "Choose video file";
        analyze_media = analyze_media || label == "Extract events and diagnose";
        bounded_sampling_disclosure = bounded_sampling_disclosure ||
            label.find("sampled frames") != std::string_view::npos;
    }
    for (int index = 0; index < matches_page->children(); ++index) {
        const auto* child = matches_page->child(index);
        const std::string_view label = child->label() == nullptr ? "" : child->label();
        match_quality_disclosure = match_quality_disclosure ||
            (label.find("Candidate coverage") != std::string_view::npos &&
             label.find("confidence") != std::string_view::npos &&
             label.find("alternate-offset score") != std::string_view::npos);
        false_match_disclosure = false_match_disclosure ||
            label.find("Music, cuts, flashes, exposure changes, and camera movement") !=
                std::string_view::npos;
    }

    CHECK(audio_picker);
    CHECK(video_picker);
    CHECK(analyze_media);
    CHECK(bounded_sampling_disclosure);
    CHECK(match_quality_disclosure);
    CHECK(false_match_disclosure);
}
