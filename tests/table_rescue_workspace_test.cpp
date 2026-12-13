// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/table_rescue_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

struct WorkspaceCopy {
    std::vector<std::string> labels;
    std::vector<std::string> tooltips;
};

void collect_workspace_text(const Fl_Group& group, WorkspaceCopy& result) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        if (child->label() != nullptr) result.labels.emplace_back(child->label());
        if (child->tooltip() != nullptr) result.tooltips.emplace_back(child->tooltip());
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child)) {
            collect_workspace_text(*nested, result);
        }
    }
}

[[nodiscard]] bool contains(const std::vector<std::string>& values,
                            std::string_view expected) {
    return std::ranges::any_of(values, [expected](const auto& value) {
        return value.find(expected) != std::string::npos;
    });
}

} // namespace

TEST_CASE("Table Rescue exposes bounded local PDF and raster source workflows") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::TableRescueWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    REQUIRE(std::string_view(page->label() == nullptr ? "" : page->label()) == "Table Rescue");

    WorkspaceCopy visible;
    collect_workspace_text(*page, visible);
    CHECK(contains(visible.labels, "Choose source"));
    CHECK(contains(visible.labels, "Clear source"));
    CHECK(contains(visible.labels, "Analyze source"));
    CHECK(contains(visible.labels, "Use full image"));
    CHECK(contains(visible.labels, "OCR data"));
    CHECK(contains(visible.labels, "Enable OCR"));
    CHECK(contains(visible.labels, "Managed pack"));
    CHECK(contains(visible.labels, "Refresh"));
    CHECK(contains(visible.labels, "Use pack"));
    CHECK(contains(visible.labels, "Raster crop: no image loaded"));
    CHECK(contains(visible.labels, "Existing source files are never changed"));

    CHECK(contains(visible.tooltips, "128 MiB"));
    CHECK(contains(visible.tooltips, "extracted table text, and export preview"));
    CHECK(contains(visible.tooltips, "16 million decoded pixels"));
    CHECK(contains(visible.tooltips, "crop in source-image pixels"));
    CHECK(contains(visible.tooltips, "injected isolated local PDFium evidence provider"));
    CHECK(contains(visible.tooltips, "multiple packs are never guessed"));
    CHECK(contains(visible.tooltips, "installed local OCR language packs"));
}

