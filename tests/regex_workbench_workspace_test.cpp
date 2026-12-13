// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/regex_workbench_workspace.h"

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

TEST_CASE("Regex Workbench exposes bounded RE2 matching, captures, preview, and escaping") {
    Fl_Tabs parent_tabs(0, 0, 1200, 800);
    nudglet::desktop::RegexWorkbenchWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(std::string_view(page->label() == nullptr ? "" : page->label()) == "Regex Workbench");

    std::vector<std::string> labels;
    collect_labels(*page, labels);
    CHECK(has_label(labels, "Input text (UTF-8, up to 1 MiB)"));
    CHECK(has_label(labels, "Pattern (RE2; lookaround and backreferences are unsupported)"));
    CHECK(has_label(labels, "Replacement (optional; RE2 rewrite uses \\1 through \\9)"));
    CHECK(has_label(labels, "Literal text to escape"));
    CHECK(has_label(labels, "Run matches"));
    CHECK(has_label(labels, "Escape literal"));
    CHECK(has_label(labels, "Use replacement (empty text removes matches)"));
    CHECK(has_label(labels, "Cancel"));
    CHECK(has_label(labels, "Matches, locations, captures, and warnings"));
    CHECK(has_label(labels, "Replacement preview (source remains unchanged)"));
    CHECK(has_label(labels, "non-backtracking RE2"));
    CHECK(has_label(labels, "10,000 matches"));
}

