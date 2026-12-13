// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/searchable_pdf_maker_workspace.h"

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

TEST_CASE("Searchable PDF Maker exposes local providers, review, and verification boundaries") {
    Fl_Tabs parent_tabs(0, 0, 1280, 900);
    nudglet::desktop::SearchablePdfMakerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(std::string_view(page->label() == nullptr ? "" : page->label()) == "Searchable PDF Maker");

    std::vector<std::string> labels;
    collect_labels(*page, labels);
    CHECK(has_label(labels, "Create a new PDF with an invisible OCR text layer"));
    CHECK(has_label(labels, "PDFium, Tesseract, and PoDoFo run as local providers"));
    CHECK(has_label(labels, "Source PDF"));
    CHECK(has_label(labels, "Font file"));
    CHECK(has_label(labels, "Tessdata folder"));
    CHECK(has_label(labels, "New output PDF"));
    CHECK(has_label(labels, "Selected model and BCP-47 tag"));
    CHECK(has_label(labels, "Create and verify PDF"));
    CHECK(has_label(labels, "Unsupported encryption"));
    CHECK(has_label(labels, "Coverage and output review"));
}
