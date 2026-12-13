// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/scroll_capture_stitcher_workspace.h"

#include "nudglet/diagnostics/scroll_capture_stitcher.h"

#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

template <typename WidgetType>
WidgetType* find_widget(Fl_Group& group, std::string_view label_fragment = {}) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr) {
            const char* label = child->label();
            if (label_fragment.empty() ||
                (label != nullptr && std::string_view(label).find(label_fragment) != std::string_view::npos)) {
                return match;
            }
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* match = find_widget<WidgetType>(*nested, label_fragment); match != nullptr) return match;
        }
    }
    return nullptr;
}

Fl_Group& make_workspace_page(Fl_Tabs& tabs) {
    REQUIRE(tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(tabs.child(0));
    REQUIRE(page != nullptr);
    return *page;
}

} // namespace

namespace {

using CaptureFrameResult = nudglet::OperationResult<
    std::optional<nudglet::diagnostics::OwnedScrollCaptureFrame>>;

class ScriptedScrollCaptureProvider final : public nudglet::diagnostics::ScrollCaptureFrameProvider {
public:
    ScriptedScrollCaptureProvider(std::shared_ptr<std::atomic<std::size_t>> call_count,
                                  bool cancel_after_first_frame)
        : call_count_(std::move(call_count)), cancel_after_first_frame_(cancel_after_first_frame) {}

    [[nodiscard]] CaptureFrameResult capture_next_frame(std::size_t,
                                                          std::stop_token cancellation) override {
        const auto call = call_count_->fetch_add(1U, std::memory_order_relaxed);
        if (cancellation.stop_requested()) {
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "Scripted screen capture was cancelled."};
        }
        if (call == 0U) {
            nudglet::diagnostics::OwnedScrollCaptureFrame frame;
            frame.width = 2U;
            frame.height = 2U;
            frame.row_stride = 8U;
            frame.pixel_format = nudglet::diagnostics::ScrollCapturePixelFormat::rgba32;
            frame.pixels = {
                20U, 40U, 60U, 255U, 30U, 50U, 70U, 255U,
                40U, 60U, 80U, 255U, 50U, 70U, 90U, 255U};
            return std::optional<nudglet::diagnostics::OwnedScrollCaptureFrame>(std::move(frame));
        }
        if (cancel_after_first_frame_) {
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled,
                                           "Scripted screen capture was cancelled."};
        }
        return std::optional<nudglet::diagnostics::OwnedScrollCaptureFrame>{};
    }

private:
    std::shared_ptr<std::atomic<std::size_t>> call_count_;
    bool cancel_after_first_frame_{};
};

template <typename Predicate>
bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        Fl::wait(0.01);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

Fl_Box* find_status_box(Fl_Group& group, int expected_y) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child); box != nullptr && box->y() == expected_y) return box;
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* box = find_status_box(*nested, expected_y); box != nullptr) return box;
        }
    }
    return nullptr;
}

} // namespace

TEST_CASE("Scroll Capture Stitcher exposes local import and reorder controls with safe empty-state gates") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* captures = find_widget<Fl_Browser>(page);
    auto* add = find_widget<Fl_Button>(page, "Add screenshots");
    auto* capture_screen = find_widget<Fl_Button>(page, "Capture screen");
    auto* move_up = find_widget<Fl_Button>(page, "Move up");
    auto* move_down = find_widget<Fl_Button>(page, "Move down");
    auto* remove = find_widget<Fl_Button>(page, "Remove");
    auto* clear = find_widget<Fl_Button>(page, "Clear");
    auto* align = find_widget<Fl_Button>(page, "Align & preview");

    REQUIRE(captures != nullptr);
    REQUIRE(add != nullptr);
    REQUIRE(capture_screen != nullptr);
    REQUIRE(move_up != nullptr);
    REQUIRE(move_down != nullptr);
    REQUIRE(remove != nullptr);
    REQUIRE(clear != nullptr);
    REQUIRE(align != nullptr);

    CHECK(captures->size() == 0);
    CHECK(add->active());
    CHECK(capture_screen->active());
    CHECK_FALSE(move_up->active());
    CHECK_FALSE(move_down->active());
    CHECK_FALSE(remove->active());
    CHECK_FALSE(clear->active());
    CHECK_FALSE(align->active());

    const auto* capture_caption = find_widget<Fl_Widget>(page, "Imported and captured frames can be reordered");
    REQUIRE(capture_caption != nullptr);
    CHECK(std::string_view(capture_caption->label()).find("reviewed, and removed") != std::string_view::npos);
}

TEST_CASE("Scroll Capture Stitcher keeps seam review and export unavailable until alignment succeeds") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* align = find_widget<Fl_Button>(page, "Align & preview");
    auto* rerender = find_widget<Fl_Button>(page, "Re-render preview");
    auto* apply_seam = find_widget<Fl_Button>(page, "Apply row");
    auto* automatic_seam = find_widget<Fl_Button>(page, "Use automatic");
    auto* seam_row = find_widget<Fl_Int_Input>(page);
    auto* cancel = find_widget<Fl_Button>(page, "Cancel");
    auto* output_chooser = find_widget<Fl_Button>(page, "Choose output");

    REQUIRE(align != nullptr);
    REQUIRE(rerender != nullptr);
    REQUIRE(apply_seam != nullptr);
    REQUIRE(automatic_seam != nullptr);
    REQUIRE(seam_row != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(output_chooser != nullptr);

    CHECK_FALSE(align->active());
    CHECK_FALSE(rerender->active());
    CHECK_FALSE(apply_seam->active());
    CHECK_FALSE(automatic_seam->active());
    CHECK_FALSE(seam_row->active());
    CHECK_FALSE(cancel->active());
    CHECK(output_chooser->active());

    auto* workflow_instructions = find_widget<Fl_Multiline_Output>(page, "Guided workflow:");
    REQUIRE(workflow_instructions != nullptr);
    const std::string_view instructions(workflow_instructions->label());
    CHECK(instructions.find("Align & preview") != std::string_view::npos);
    CHECK(instructions.find("review each join") != std::string_view::npos);
    CHECK(instructions.find("Low-confidence joins stay blocked") != std::string_view::npos);
    CHECK(instructions.find("Export reviewed always rerenders from the current seam rows") != std::string_view::npos);
}

TEST_CASE("Scroll Capture Stitcher documents finish and cancel choices and bounded guided capture behavior") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* workflow_instructions = find_widget<Fl_Multiline_Output>(page, "Guided workflow:");
    REQUIRE(workflow_instructions != nullptr);
    const std::string_view workflow(workflow_instructions->label());
    CHECK(workflow.find("Capture next, Finish, or Cancel") != std::string_view::npos);
    CHECK(workflow.find("Nudglet windows are hidden during pixel capture") != std::string_view::npos);
    CHECK(workflow.find("Captures include the full display") != std::string_view::npos);
    CHECK(workflow.find("32 captures") != std::string_view::npos);
    CHECK(workflow.find("16 MP / 64 MiB RGBA") != std::string_view::npos);

    auto* intro = find_widget<Fl_Widget>(page, "Capture a chosen display on demand");
    REQUIRE(intro != nullptr);
    const std::string_view intro_text(intro->label());
    CHECK(intro_text.find("Nudglet never controls the source app") != std::string_view::npos);
    CHECK(intro_text.find("32 frames") != std::string_view::npos);
    CHECK(intro_text.find("64 MiB per-image") != std::string_view::npos);
}

TEST_CASE("Scroll Capture Stitcher injects local file selection and preserves reorder actions") {
    const std::vector<std::filesystem::path> chosen_paths{
        std::filesystem::temp_directory_path() / "nudglet-stitch-first.png",
        std::filesystem::temp_directory_path() / "nudglet-stitch-second.png",
        std::filesystem::temp_directory_path() / "nudglet-stitch-third.png"};
    std::size_t remaining_limit = 0U;
    std::string output_extension;
    nudglet::desktop::ScrollCaptureStitcherWorkspaceCallbacks callbacks;
    callbacks.choose_capture_files = [&](std::size_t maximum_remaining, std::string&) {
        remaining_limit = maximum_remaining;
        return std::optional<std::vector<std::filesystem::path>>(chosen_paths);
    };
    callbacks.choose_output_path = [&](std::string_view extension, std::string&) {
        output_extension = extension;
        return std::optional<std::filesystem::path>(
            std::filesystem::temp_directory_path() / "nudglet-stitch-output.png");
    };

    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs, std::move(callbacks));
    auto& page = make_workspace_page(tabs);
    auto* captures = find_widget<Fl_Browser>(page);
    auto* add = find_widget<Fl_Button>(page, "Add screenshots");
    auto* move_down = find_widget<Fl_Button>(page, "Move down");
    auto* choose_output = find_widget<Fl_Button>(page, "Choose output");
    auto* status = find_status_box(page, page.y() + 194);
    REQUIRE(captures != nullptr);
    REQUIRE(add != nullptr);
    REQUIRE(move_down != nullptr);
    REQUIRE(choose_output != nullptr);
    REQUIRE(status != nullptr);

    add->do_callback();
    CHECK(remaining_limit == 32U);
    CHECK(captures->size() == 3);
    captures->value(1);
    captures->do_callback();
    move_down->do_callback();
    CHECK(captures->value() == 2);
    CHECK(std::string_view(status->label()).find("Capture order updated") != std::string_view::npos);

    choose_output->do_callback();
    CHECK(output_extension == ".png");
    CHECK(std::string_view(choose_output->label()).find("PNG output selected") != std::string_view::npos);
}

TEST_CASE("Scroll Capture Stitcher keeps captured frames when the injected provider finishes") {
    auto calls = std::make_shared<std::atomic<std::size_t>>(0U);
    nudglet::desktop::ScrollCaptureStitcherWorkspaceCallbacks callbacks;
    callbacks.make_capture_provider = [calls] {
        return std::make_unique<ScriptedScrollCaptureProvider>(calls, false);
    };
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs, std::move(callbacks));
    auto& page = make_workspace_page(tabs);
    auto* captures = find_widget<Fl_Browser>(page);
    auto* capture_screen = find_widget<Fl_Button>(page, "Capture screen");
    auto* status = find_status_box(page, page.y() + 194);
    REQUIRE(captures != nullptr);
    REQUIRE(capture_screen != nullptr);
    REQUIRE(status != nullptr);

    capture_screen->do_callback();
    REQUIRE(pump_until([&] { return captures->size() == 1 && capture_screen->active(); }));
    CHECK(std::string_view(capture_screen->label()).find("Capture next") != std::string_view::npos);
    capture_screen->do_callback();
    CHECK(pump_until([&] {
        return std::string_view(status->label()).find("Screen capture session finished") != std::string_view::npos;
    }));
    CHECK(captures->size() == 1);
    CHECK(calls->load(std::memory_order_relaxed) == 2U);
}

TEST_CASE("Scroll Capture Stitcher preserves captured frames when the injected provider cancels") {
    auto calls = std::make_shared<std::atomic<std::size_t>>(0U);
    nudglet::desktop::ScrollCaptureStitcherWorkspaceCallbacks callbacks;
    callbacks.make_capture_provider = [calls] {
        return std::make_unique<ScriptedScrollCaptureProvider>(calls, true);
    };
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ScrollCaptureStitcherWorkspace workspace(tabs, std::move(callbacks));
    auto& page = make_workspace_page(tabs);
    auto* captures = find_widget<Fl_Browser>(page);
    auto* capture_screen = find_widget<Fl_Button>(page, "Capture screen");
    auto* status = find_status_box(page, page.y() + 194);
    REQUIRE(captures != nullptr);
    REQUIRE(capture_screen != nullptr);
    REQUIRE(status != nullptr);

    capture_screen->do_callback();
    REQUIRE(pump_until([&] { return captures->size() == 1 && capture_screen->active(); }));
    capture_screen->do_callback();
    CHECK(pump_until([&] {
        const std::string_view current_status(status->label());
        return current_status.find("Scripted screen capture was cancelled") != std::string_view::npos &&
               current_status.find("Previously captured frames remain") != std::string_view::npos;
    }));
    CHECK(captures->size() == 1);
    CHECK(calls->load(std::memory_order_relaxed) == 2U);
}

