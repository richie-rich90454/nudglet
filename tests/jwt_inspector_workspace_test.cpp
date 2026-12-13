// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/jwt_inspector_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <string>
#include <string_view>
#include <vector>

namespace {

void collect_labels(const Fl_Group& group, std::vector<std::string>& labels) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        labels.emplace_back(child->label() == nullptr ? "" : child->label());
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child)) collect_labels(*nested, labels);
    }
}

[[nodiscard]] bool has_label(const std::vector<std::string>& labels, std::string_view expected) {
    return std::ranges::any_of(labels, [expected](const auto& label) {
        return label.find(expected) != std::string::npos;
    });
}

} // namespace

TEST_CASE("JWT inspector workspace discloses decode-only behavior and gates sensitive values") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::JwtInspectorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(std::string_view(page->label() == nullptr ? "" : page->label()) == "JWT / JWS Inspector");

    std::vector<std::string> labels;
    collect_labels(*page, labels);
    CHECK(has_label(labels, "Decode compact JWT/JWS locally"));
    CHECK(has_label(labels, "never verifies signatures"));
    CHECK(has_label(labels, "Inspect JWT/JWS"));
    CHECK(has_label(labels, "Reveal decoded values (sensitive)"));
    CHECK(has_label(labels, "Compact token (up to 1 MiB"));
}
