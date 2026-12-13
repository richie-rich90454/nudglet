// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/filename_portability_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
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

namespace {

namespace diagnostics = nudglet::diagnostics;
using nudglet::desktop::FilenamePortabilityWorkspace;
using nudglet::desktop::FilenamePortabilityWorkspaceDependencies;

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

Fl_Box* find_box_at_y(Fl_Group& group, int expected_y) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child); box != nullptr && box->y() == expected_y) return box;
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* box = find_box_at_y(*nested, expected_y); box != nullptr) return box;
        }
    }
    return nullptr;
}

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

[[nodiscard]] diagnostics::FilenamePortabilityReport make_report(diagnostics::DriveTarget target) {
    diagnostics::FilenamePortabilityReport report;
    report.target = target;
    report.entries_scanned = 30U;
    report.files_scanned = 30U;
    report.changes.reserve(30U);
    for (std::size_t index = 0; index < 30U; ++index) {
        diagnostics::FilenamePortabilityChange change;
        change.current_relative_path = index == 0U
            ? "folder/\xE2\x80\xAEhidden@name.txt"
            : "folder/current-" + std::to_string(index) + ".txt";
        change.proposed_relative_path = index == 0U
            ? "folder/visible-name.txt"
            : "folder/portable-" + std::to_string(index) + ".txt";
        change.reasons.push_back(index == 0U ? "invalid_character_replaced" : "collision_resolved");
        report.changes.push_back(std::move(change));
    }
    return report;
}

[[nodiscard]] std::string_view browser_text(const Fl_Browser& browser, int row) {
    const char* text = browser.text(row);
    return text == nullptr ? std::string_view{} : std::string_view(text);
}

} // namespace

TEST_CASE("Filename portability workspace routes local review, pages results, and clears stale previews") {
    const auto selected_root = std::filesystem::temp_directory_path() / "private portability root";
    auto picker_called = std::make_shared<std::atomic<bool>>(false);
    auto scan_called = std::make_shared<std::atomic<bool>>(false);
    FilenamePortabilityWorkspaceDependencies dependencies;
    dependencies.choose_directory = [selected_root, picker_called](std::string&) {
        picker_called->store(true, std::memory_order_release);
        return std::optional<std::filesystem::path>{selected_root};
    };
    dependencies.scan = [selected_root, scan_called](
        const std::filesystem::path& root, const diagnostics::FilenamePortabilityOptions& options,
        std::stop_token cancellation) -> nudglet::OperationResult<diagnostics::FilenamePortabilityReport> {
        scan_called->store(root == selected_root && options.target == diagnostics::DriveTarget::windows &&
                           options.maximum_entries == 50'000U && !cancellation.stop_requested(),
                           std::memory_order_release);
        return make_report(options.target);
    };

    Fl_Tabs tabs(0, 0, 1200, 900);
    FilenamePortabilityWorkspace workspace(tabs, std::move(dependencies));
    auto& page = make_workspace_page(tabs);
    auto* root = find_widget<Fl_Input>(page);
    auto* choose = find_widget<Fl_Button>(page, "Choose directory");
    auto* scan = find_widget<Fl_Button>(page, "Preview filename changes");
    auto* target = find_widget<Fl_Choice>(page);
    auto* next = find_widget<Fl_Button>(page, "Next page");
    auto* previous = find_widget<Fl_Button>(page, "Previous page");
    auto* changes = find_widget<Fl_Hold_Browser>(page);
    auto* details = find_widget<Fl_Multiline_Input>(page);
    auto* summary = find_box_at_y(page, page.y() + 230);
    auto* status = find_box_at_y(page, page.y() + 190);
    REQUIRE(root != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(scan != nullptr);
    REQUIRE(target != nullptr);
    REQUIRE(next != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(changes != nullptr);
    REQUIRE(details != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(status != nullptr);

    choose->do_callback();
    CHECK(picker_called->load(std::memory_order_acquire));
    CHECK(std::string_view(root->value()).size() <= (16U << 10U));
    scan->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(status->label()).find("Preview complete") != std::string_view::npos;
    }));
    CHECK(scan_called->load(std::memory_order_acquire));
    REQUIRE(changes->size() == 25);
    CHECK_FALSE(previous->active());
    CHECK(next->active());
    CHECK(browser_text(*changes, 1).find("\\u202E") != std::string_view::npos);
    CHECK(browser_text(*changes, 1).find("\\x40") != std::string_view::npos);
    CHECK(browser_text(*changes, 1).find("hidden@name") == std::string_view::npos);

    changes->value(1);
    changes->do_callback();
    CHECK(std::string_view(details->value()).find("\\u202Ehidden@name") != std::string_view::npos);
    next->do_callback();
    CHECK(changes->size() == 5);
    CHECK(previous->active());
    CHECK_FALSE(next->active());
    previous->do_callback();
    CHECK(changes->size() == 25);

    target->value(1);
    target->do_callback();
    CHECK(changes->size() == 0);
    CHECK(std::string_view(summary->label()).find("changed") != std::string_view::npos);
    CHECK(std::string_view(status->label()).find("cleared") != std::string_view::npos);
}

TEST_CASE("Filename portability workspace rejects unsafe picker errors and scan errors") {
    SECTION("picker errors do not display an injected filesystem path") {
        const std::string private_path = "C:\\Users\\person\\private\\folder";
        FilenamePortabilityWorkspaceDependencies dependencies;
        dependencies.choose_directory = [private_path](std::string& error)
            -> std::optional<std::filesystem::path> {
            error = "failed at " + private_path;
            return std::nullopt;
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        FilenamePortabilityWorkspace workspace(tabs, std::move(dependencies));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Choose directory");
        auto* status = find_box_at_y(page, page.y() + 190);
        REQUIRE(choose != nullptr);
        REQUIRE(status != nullptr);
        choose->do_callback();
        CHECK(std::string_view(status->label()).find("picker could not select") != std::string_view::npos);
        CHECK(std::string_view(status->label()).find(private_path) == std::string_view::npos);
    }

    SECTION("failed scans clear findings and return the workspace to idle") {
        FilenamePortabilityWorkspaceDependencies dependencies;
        dependencies.scan = [](const std::filesystem::path&,
            const diagnostics::FilenamePortabilityOptions&, std::stop_token)
            -> nudglet::OperationResult<diagnostics::FilenamePortabilityReport> {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                           "Scripted local scan failure."};
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        FilenamePortabilityWorkspace workspace(tabs, std::move(dependencies));
        auto& page = make_workspace_page(tabs);
        auto* root = find_widget<Fl_Input>(page);
        auto* scan = find_widget<Fl_Button>(page, "Preview filename changes");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel scan");
        auto* changes = find_widget<Fl_Hold_Browser>(page);
        auto* details = find_widget<Fl_Multiline_Input>(page);
        auto* status = find_box_at_y(page, page.y() + 190);
        REQUIRE(root != nullptr);
        REQUIRE(scan != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(changes != nullptr);
        REQUIRE(details != nullptr);
        REQUIRE(status != nullptr);
        root->value("/injected/local/root");
        scan->do_callback();
        REQUIRE(pump_until([&] {
            return std::string_view(status->label()).find("Scan incomplete") != std::string_view::npos;
        }));
        CHECK(changes->size() == 0);
        CHECK(scan->active());
        CHECK_FALSE(cancel->active());
        CHECK(std::string_view(details->value()).find("Scripted local scan failure") != std::string_view::npos);
    }
}

TEST_CASE("Filename portability workspace discards a result when the scan is cancelled") {
    using namespace std::chrono_literals;
    auto scan_started = std::make_shared<std::atomic<bool>>(false);
    FilenamePortabilityWorkspaceDependencies dependencies;
    dependencies.scan = [scan_started](const std::filesystem::path&,
        const diagnostics::FilenamePortabilityOptions& options, std::stop_token cancellation)
        -> nudglet::OperationResult<diagnostics::FilenamePortabilityReport> {
        scan_started->store(true, std::memory_order_release);
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(1ms);
        return make_report(options.target);
    };
    Fl_Tabs tabs(0, 0, 1200, 900);
    FilenamePortabilityWorkspace workspace(tabs, std::move(dependencies));
    auto& page = make_workspace_page(tabs);
    auto* root = find_widget<Fl_Input>(page);
    auto* scan = find_widget<Fl_Button>(page, "Preview filename changes");
    auto* cancel = find_widget<Fl_Button>(page, "Cancel scan");
    auto* changes = find_widget<Fl_Hold_Browser>(page);
    auto* status = find_box_at_y(page, page.y() + 190);
    REQUIRE(root != nullptr);
    REQUIRE(scan != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(changes != nullptr);
    REQUIRE(status != nullptr);
    root->value("/injected/cancellable/root");
    scan->do_callback();
    REQUIRE(pump_until([&] { return scan_started->load(std::memory_order_acquire); }));
    cancel->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(status->label()).find("Scan incomplete") != std::string_view::npos;
    }));
    CHECK(changes->size() == 0);
    CHECK(scan->active());
    CHECK_FALSE(cancel->active());
}
