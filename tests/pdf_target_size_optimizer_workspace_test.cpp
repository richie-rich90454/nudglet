// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/pdf_target_size_optimizer_workspace.h"

#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <string_view>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view wanted) {
    for (int index = 0; index < group.children(); ++index) {
        const Fl_Widget* child = group.child(index);
        if (label_of(*child) == wanted) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label(*nested, wanted)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] bool contains_choice_item(const Fl_Group& group, std::string_view wanted) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (const auto* choice = dynamic_cast<const Fl_Choice*>(child); choice != nullptr) {
            for (int item = 0; item < choice->size(); ++item) {
                const char* text = choice->text(item);
                if (text != nullptr && wanted == text) return true;
            }
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_choice_item(*nested, wanted)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] const Fl_Widget* find_label(const Fl_Group& group, std::string_view wanted) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (label_of(*child) == wanted) return child;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr) {
            if (const auto* found = find_label(*nested, wanted); found != nullptr) return found;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Keep This Page Sharp exposes explicit measurements, protection, and honest plan review") {
    Fl_Tabs parent_tabs(0, 0, 1280, 900);
    nudglet::desktop::PdfTargetSizeOptimizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Source bytes"));
    CHECK(contains_label(*page, "Maximum target"));
    CHECK(contains_label(*page, "Shared fixed bytes"));
    CHECK(contains_label(*page, "Maximum image loss"));
    CHECK(contains_label(*page, "Minimum image pixels"));
    CHECK(contains_label(*page, "Quality for selected image"));
    CHECK(contains_label(*page, "Apply to selected image"));
    CHECK(contains_label(*page, "I independently measured every page and image; this workspace does not inspect the source PDF."));
    CHECK(contains_label(*page, "Shared or unsupported image data is accounted as fixed/protected content, not as mutable candidates."));
    CHECK(contains_label(*page, "Plan target size"));
    CHECK(contains_label(*page, "Cancel"));
    CHECK(contains_label(*page, "Page facts"));
    CHECK(contains_label(*page, "Image assets"));
    CHECK(contains_label(*page, "Plan review"));
    CHECK(contains_label(*page, "Protect this entire page"));
    CHECK(contains_label(*page, "Protect this image from recompression"));
    CHECK(contains_label(*page, "Measured changed-image candidates (source option is supplied automatically)"));
    CHECK(contains_label(*page, "Image decisions"));
    CHECK(contains_label(*page, "Local PDF"));
    CHECK(contains_label(*page, "Choose PDF"));
    CHECK(contains_label(*page, "Inspect"));
    CHECK(contains_label(*page, "Save compact copy"));
    CHECK(contains_label(*page, "Maximum bytes"));
    CHECK(contains_label(*page, "Maximum quality loss"));
    CHECK(contains_label(*page, "Max setting proxy"));
    CHECK(contains_label(*page, "Minimum pixels"));
    CHECK(contains_label(*page, "Optimize to target…"));
    CHECK(contains_label(*page, "Choose PDFium worker"));
    CHECK(contains_label(*page, "Compare page"));
    CHECK(contains_label(*page, "Pages — check those to protect"));
    CHECK(contains_label(*page, "Image resources — check to protect"));
    CHECK(contains_label(*page, "Proxy tracks FFmpeg qscale, not perceived quality. Explicit settings apply exactly or fail; others stay automatic."));
    CHECK(contains_label(*page, "Inspect local PDF resources, create a lossless compact copy, or recompress eligible JPEG images toward a measured byte limit. Selected pages/images can be protected; PDFium can compare affected pages before and after."));
    CHECK(contains_label(*page, "qpdf inspects PDF structure and image resources. Optimize only supported JPEG images toward a maximum byte target while keeping selected pages/images protected and preserving vectors/fonts. Unsupported image types stay unchanged; whole-document rasterization is never used."));
}

TEST_CASE("Keep This Page Sharp gates exact per-image quality choices until a local image is inspected") {
    Fl_Tabs parent_tabs(0, 0, 1280, 900);
    nudglet::desktop::PdfTargetSizeOptimizerWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    const auto* page = dynamic_cast<const Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);

    CHECK(contains_label(*page, "Quality for selected image"));
    CHECK(contains_label(*page, "Apply to selected image"));
    CHECK(contains_label(*page, "Proxy tracks FFmpeg qscale, not perceived quality. Explicit settings apply exactly or fail; others stay automatic."));
    CHECK(contains_choice_item(*page, "Automatic target search"));
    CHECK(contains_choice_item(*page, "JPEG quality 95"));
    CHECK(contains_choice_item(*page, "JPEG quality 20"));

    const auto* apply = find_label(*page, "Apply to selected image");
    REQUIRE(apply != nullptr);
    CHECK(dynamic_cast<const Fl_Button*>(apply) != nullptr);
    CHECK_FALSE(apply->active());

    const auto* optimize = find_label(*page, "Optimize to target…");
    REQUIRE(optimize != nullptr);
    CHECK_FALSE(optimize->active());

    const auto* save_copy = find_label(*page, "Save compact copy");
    REQUIRE(save_copy != nullptr);
    CHECK_FALSE(save_copy->active());

    const auto* inspect = find_label(*page, "Inspect");
    REQUIRE(inspect != nullptr);
    CHECK_FALSE(inspect->active());
}
