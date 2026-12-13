// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/log_timeline_correlator_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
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

Fl_Box* find_status(Fl_Group& group) {
    const int expected_y = group.y() + 352;
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child); box != nullptr && box->y() == expected_y) return box;
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* box = find_status(*nested); box != nullptr) return box;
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

[[nodiscard]] std::string_view browser_text(const Fl_Browser& browser, int row) {
    const char* text = browser.text(row);
    return text == nullptr ? std::string_view{} : std::string_view(text);
}

constexpr std::string_view kPrivateLog = "2024-01-02T03:04:05.123Z user_token=private-value\n";

} // namespace

TEST_CASE("Log Timeline workspace rejects empty input and defaults to private message handling") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::LogTimelineCorrelatorWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* analyze = find_widget<Fl_Button>(page, "Correlate logs");
    auto* include_messages = find_widget<Fl_Check_Button>(page, "Include raw log messages");
    auto* events = find_widget<Fl_Browser>(page, "Timeline events");
    auto* status = find_status(page);
    REQUIRE(analyze != nullptr);
    REQUIRE(include_messages != nullptr);
    REQUIRE(events != nullptr);
    REQUIRE(status != nullptr);

    CHECK(include_messages->value() == 0);
    CHECK(events->size() == 0);
    analyze->do_callback();
    CHECK(std::string_view(status->label()).find("Select one or more local log files or paste log text") !=
          std::string_view::npos);
    CHECK(events->size() == 0);
}

TEST_CASE("Log Timeline workspace hides messages until opted in and invalidates changed preferences") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::LogTimelineCorrelatorWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* paste = find_widget<Fl_Multiline_Input>(page);
    auto* include_messages = find_widget<Fl_Check_Button>(page, "Include raw log messages");
    auto* analyze = find_widget<Fl_Button>(page, "Correlate logs");
    auto* events = find_widget<Fl_Browser>(page, "Timeline events");
    auto* occurrences = find_widget<Fl_Browser>(page, "Selected event occurrences");
    auto* status = find_status(page);
    REQUIRE(paste != nullptr);
    REQUIRE(include_messages != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(events != nullptr);
    REQUIRE(occurrences != nullptr);
    REQUIRE(status != nullptr);

    CHECK(include_messages->value() == 0);
    paste->value(std::string(kPrivateLog).c_str());
    paste->do_callback();
    analyze->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Finished 1 source") != std::string_view::npos; }));
    REQUIRE(events->size() == 1);
    CHECK(browser_text(*events, 1).find("private-value") == std::string_view::npos);
    events->value(1);
    events->do_callback();
    CHECK(occurrences->size() == 1);
    CHECK(browser_text(*occurrences, 1).find("private-value") == std::string_view::npos);

    include_messages->value(1);
    include_messages->do_callback();
    CHECK(events->size() == 0);
    CHECK(occurrences->size() == 0);
    CHECK(std::string_view(status->label()).find("Inputs changed") != std::string_view::npos);

    analyze->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Finished 1 source") != std::string_view::npos; }));
    REQUIRE(events->size() == 1);
    CHECK(browser_text(*events, 1).find("private-value") != std::string_view::npos);
}

TEST_CASE("Log Timeline workspace clears results when timezone settings change") {
    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::LogTimelineCorrelatorWorkspace workspace(tabs);
    auto& page = make_workspace_page(tabs);

    auto* paste = find_widget<Fl_Multiline_Input>(page);
    auto* timezone = find_widget<Fl_Input>(page, "Default UTC offset min");
    auto* analyze = find_widget<Fl_Button>(page, "Correlate logs");
    auto* events = find_widget<Fl_Browser>(page, "Timeline events");
    auto* status = find_status(page);
    REQUIRE(paste != nullptr);
    REQUIRE(timezone != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(events != nullptr);
    REQUIRE(status != nullptr);

    paste->value("2024-01-02T03:04:05.123Z ready\n");
    paste->do_callback();
    analyze->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Finished 1 source") != std::string_view::npos; }));
    REQUIRE(events->size() == 1);

    timezone->value("60");
    timezone->do_callback();
    CHECK(events->size() == 0);
    CHECK(std::string_view(status->label()).find("Inputs changed") != std::string_view::npos);
}

TEST_CASE("Log Timeline workspace reports source errors and completes cancellation through injected local I/O") {
    using namespace std::chrono_literals;
    const auto selected_path = std::filesystem::temp_directory_path() / "nudglet-log-timeline-injected.log";

    SECTION("read failures restore the idle controls and leave no report") {
        nudglet::desktop::LogTimelineCorrelatorWorkspaceCallbacks callbacks;
        callbacks.choose_files = [selected_path](std::size_t maximum_remaining, std::string&) {
            CHECK(maximum_remaining > 0U);
            return std::optional<std::vector<std::filesystem::path>>{
                std::vector<std::filesystem::path>{selected_path}};
        };
        callbacks.read_local_file = [](const std::filesystem::path&, std::size_t, std::stop_token) {
            return nudglet::OperationResult<std::string>(nudglet::OperationError{
                nudglet::OperationErrorCode::io_error, "Scripted source read failed."});
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        nudglet::desktop::LogTimelineCorrelatorWorkspace workspace(tabs, std::move(callbacks));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Add log files");
        auto* analyze = find_widget<Fl_Button>(page, "Correlate logs");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel");
        auto* events = find_widget<Fl_Browser>(page, "Timeline events");
        auto* status = find_status(page);
        REQUIRE(choose != nullptr);
        REQUIRE(analyze != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(events != nullptr);
        REQUIRE(status != nullptr);

        choose->do_callback();
        REQUIRE(events->size() == 0);
        analyze->do_callback();
        REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Scripted source read failed") != std::string_view::npos; }));
        CHECK(events->size() == 0);
        CHECK(analyze->active());
        CHECK_FALSE(cancel->active());
    }

    SECTION("cancellation while reading restores the idle controls and leaves no report") {
        auto reader_started = std::make_shared<std::atomic<bool>>(false);
        nudglet::desktop::LogTimelineCorrelatorWorkspaceCallbacks callbacks;
        callbacks.choose_files = [selected_path](std::size_t, std::string&) {
            return std::optional<std::vector<std::filesystem::path>>{
                std::vector<std::filesystem::path>{selected_path}};
        };
        callbacks.read_local_file = [reader_started](const std::filesystem::path&, std::size_t, std::stop_token cancellation)
            -> nudglet::OperationResult<std::string> {
            reader_started->store(true, std::memory_order_release);
            while (!cancellation.stop_requested()) std::this_thread::sleep_for(1ms);
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "Scripted read cancelled."};
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        nudglet::desktop::LogTimelineCorrelatorWorkspace workspace(tabs, std::move(callbacks));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Add log files");
        auto* analyze = find_widget<Fl_Button>(page, "Correlate logs");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel");
        auto* events = find_widget<Fl_Browser>(page, "Timeline events");
        auto* status = find_status(page);
        REQUIRE(choose != nullptr);
        REQUIRE(analyze != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(events != nullptr);
        REQUIRE(status != nullptr);

        choose->do_callback();
        analyze->do_callback();
        REQUIRE(pump_until([&] { return reader_started->load(std::memory_order_acquire); }));
        cancel->do_callback();
        REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Timeline analysis was cancelled") != std::string_view::npos; }));
        CHECK(events->size() == 0);
        CHECK(analyze->active());
        CHECK_FALSE(cancel->active());
    }
}
