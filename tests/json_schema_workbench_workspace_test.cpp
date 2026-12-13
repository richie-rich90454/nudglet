// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/json_schema_workbench_workspace.h"

#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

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
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child)) {
            collect_labels(*nested, labels);
        }
    }
}

[[nodiscard]] bool has_label(const std::vector<std::string>& labels, std::string_view expected) {
    return std::ranges::any_of(labels, [expected](const auto& label) {
        return label.find(expected) != std::string::npos;
    });
}

} // namespace

TEST_CASE("JSON Schema Workbench exposes local inference and bounded validation controls") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::JsonSchemaWorkbenchWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    REQUIRE(std::string_view(page->label() == nullptr ? "" : page->label()) ==
            "JSON Schema Workbench");

    std::vector<std::string> labels;
    collect_labels(*page, labels);
    CHECK(has_label(labels, "Open sample files"));
    CHECK(has_label(labels, "Infer schema"));
    CHECK(has_label(labels, "Copy schema"));
    CHECK(has_label(labels, "Use in validator"));
    CHECK(has_label(labels, "Inference coverage and cautions"));
    CHECK(has_label(labels, "Open instance file"));
    CHECK(has_label(labels, "Open schema file"));
    CHECK(has_label(labels, "Validate instance"));
    CHECK(has_label(labels, "Validation report"));
    CHECK(has_label(labels, "Observed constraints can overfit"));
}

