// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/har_timeline_explorer_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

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

Fl_Multiline_Input* find_multiline_input_at_y(Fl_Group& group, int expected_y) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* input = dynamic_cast<Fl_Multiline_Input*>(child); input != nullptr && input->y() == expected_y) {
            return input;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* input = find_multiline_input_at_y(*nested, expected_y); input != nullptr) return input;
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
    const int expected_y = group.y() + 112;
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

[[nodiscard]] std::string make_har() {
    std::string entries;
    for (int index = 0; index < 26; ++index) {
        if (!entries.empty()) entries.push_back(',');
        const auto second = index < 10 ? "0" + std::to_string(index) : std::to_string(index);
        const bool redirect = index == 0;
        const std::string url = redirect
            ? "https://example.test/start?token=private-value"
            : index == 1 ? "https://example.test/final?token=private-value"
                         : "https://example.test/repeated?token=private-value";
        entries += "{\"startedDateTime\":\"2026-01-01T00:00:" + second +
            ".000Z\",\"time\":14,\"request\":{\"method\":\"GET\",\"url\":\"" + url +
            "\",\"headers\":[],\"cookies\":[],\"queryString\":[],\"headersSize\":5,\"bodySize\":3},";
        entries += "\"response\":{\"status\":" + std::string(redirect ? "302" : "200") +
            ",\"statusText\":\"OK\",\"headers\":[],\"cookies\":[],\"content\":{\"mimeType\":\"text/html\",\"size\":24},\"headersSize\":10,\"bodySize\":20,\"redirectURL\":\"" +
            (redirect ? "https://example.test/final?token=private-value" : "") +
            "\"},\"timings\":{\"blocked\":1,\"dns\":2,\"connect\":3,\"send\":1,\"wait\":5,\"receive\":2,\"ssl\":0},\"_resourceType\":\"document\"}";
    }
    return "{\"log\":{\"version\":\"1.2\",\"creator\":{\"name\":\"test\",\"version\":\"1\"},\"entries\":[" +
           entries + "]}}";
}

} // namespace

TEST_CASE("HAR Timeline workspace keeps source private and supports paged section review") {
    const auto selected_path = std::filesystem::temp_directory_path() / "nudglet-har-timeline-injected.har";
    const auto input = make_har();
    auto chose_file = std::make_shared<std::atomic<bool>>(false);
    auto read_file = std::make_shared<std::atomic<bool>>(false);
    nudglet::desktop::HarTimelineExplorerWorkspaceDependencies dependencies;
    dependencies.choose_file = [selected_path, chose_file](std::string&) {
        chose_file->store(true, std::memory_order_release);
        return std::optional<std::filesystem::path>{selected_path};
    };
    dependencies.read_file = [input, read_file](const std::filesystem::path& path,
                                                std::size_t maximum_bytes,
                                                std::stop_token cancellation)
        -> nudglet::OperationResult<std::string> {
        read_file->store(path == std::filesystem::temp_directory_path() /
                            "nudglet-har-timeline-injected.har" && maximum_bytes >= input.size() &&
                            !cancellation.stop_requested(), std::memory_order_release);
        return input;
    };

    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::HarTimelineExplorerWorkspace workspace(tabs, std::move(dependencies));
    auto& page = make_workspace_page(tabs);
    auto* choose = find_widget<Fl_Button>(page, "Choose local HAR");
    auto* analyze = find_widget<Fl_Button>(page, "Analyze selected file");
    auto* cancel = find_widget<Fl_Button>(page, "Cancel");
    auto* next = find_widget<Fl_Button>(page, "Next page");
    auto* previous = find_widget<Fl_Button>(page, "Previous page");
    auto* source_metadata = find_widget<Fl_Check_Button>(page, "Show request URLs");
    auto* query_values = find_widget<Fl_Check_Button>(page, "Also show URL query values");
    auto* section = find_widget<Fl_Choice>(page);
    auto* items = find_widget<Fl_Hold_Browser>(page);
    auto* summary = find_multiline_input_at_y(page, page.y() + 164);
    const int detail_height = std::max(56, std::min(92, page.h() / 9));
    auto* detail = find_multiline_input_at_y(page, page.y() + page.h() - detail_height - 8);
    auto* status = find_status(page);
    REQUIRE(choose != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(next != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(source_metadata != nullptr);
    REQUIRE(query_values != nullptr);
    REQUIRE(section != nullptr);
    REQUIRE(items != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(detail != nullptr);
    REQUIRE(status != nullptr);

    CHECK(source_metadata->value() == 0);
    CHECK(query_values->value() == 0);
    CHECK_FALSE(query_values->active());
    choose->do_callback();
    CHECK(chose_file->load(std::memory_order_acquire));
    CHECK(analyze->active());
    analyze->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Analysis complete") != std::string_view::npos; }));
    CHECK(read_file->load(std::memory_order_acquire));
    REQUIRE(items->size() == 24);
    CHECK(next->active());
    items->value(1);
    items->do_callback();
    CHECK(std::string_view(detail->value()).find("example.test") == std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("private-value") == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("private-value") == std::string_view::npos);

    next->do_callback();
    CHECK(items->size() == 2);
    CHECK(previous->active());
    previous->do_callback();
    CHECK(items->size() == 24);

    for (int section_index = 1; section_index < 8; ++section_index) {
        section->value(section_index);
        section->do_callback();
        CHECK(items->size() > 0);
    }

    source_metadata->value(1);
    source_metadata->do_callback();
    CHECK(items->size() == 0);
    CHECK(query_values->active());
    query_values->value(1);
    query_values->do_callback();
    CHECK(items->size() == 0);
    analyze->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Analysis complete") != std::string_view::npos; }));
    REQUIRE(items->size() == 24);
    items->value(1);
    items->do_callback();
    CHECK(std::string_view(detail->value()).find("example.test") != std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("token=private-value") != std::string_view::npos);
}

TEST_CASE("HAR Timeline workspace clears partial reports after read failure and cancellation") {
    const auto selected_path = std::filesystem::temp_directory_path() / "nudglet-har-timeline-failing.har";

    SECTION("read failure leaves no report and returns to idle controls") {
        nudglet::desktop::HarTimelineExplorerWorkspaceDependencies dependencies;
        dependencies.choose_file = [selected_path](std::string&) {
            return std::optional<std::filesystem::path>{selected_path};
        };
        dependencies.read_file = [](const std::filesystem::path&, std::size_t, std::stop_token)
            -> nudglet::OperationResult<std::string> {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error, "scripted read failure"};
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        nudglet::desktop::HarTimelineExplorerWorkspace workspace(tabs, std::move(dependencies));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Choose local HAR");
        auto* analyze = find_widget<Fl_Button>(page, "Analyze selected file");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel");
        auto* items = find_widget<Fl_Hold_Browser>(page);
        auto* status = find_status(page);
        REQUIRE(choose != nullptr);
        REQUIRE(analyze != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(items != nullptr);
        REQUIRE(status != nullptr);
        choose->do_callback();
        analyze->do_callback();
        REQUIRE(pump_until([&] { return std::string_view(status->label()).find("could not be read completely") != std::string_view::npos; }));
        CHECK(items->size() == 0);
        CHECK(analyze->active());
        CHECK_FALSE(cancel->active());
    }

    SECTION("cancellation during local read discards the report") {
        using namespace std::chrono_literals;
        auto reader_started = std::make_shared<std::atomic<bool>>(false);
        nudglet::desktop::HarTimelineExplorerWorkspaceDependencies dependencies;
        dependencies.choose_file = [selected_path](std::string&) {
            return std::optional<std::filesystem::path>{selected_path};
        };
        dependencies.read_file = [reader_started](const std::filesystem::path&, std::size_t,
                                                    std::stop_token cancellation)
            -> nudglet::OperationResult<std::string> {
            reader_started->store(true, std::memory_order_release);
            while (!cancellation.stop_requested()) std::this_thread::sleep_for(1ms);
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "scripted cancellation"};
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        nudglet::desktop::HarTimelineExplorerWorkspace workspace(tabs, std::move(dependencies));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Choose local HAR");
        auto* analyze = find_widget<Fl_Button>(page, "Analyze selected file");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel");
        auto* items = find_widget<Fl_Hold_Browser>(page);
        auto* status = find_status(page);
        REQUIRE(choose != nullptr);
        REQUIRE(analyze != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(items != nullptr);
        REQUIRE(status != nullptr);
        choose->do_callback();
        analyze->do_callback();
        REQUIRE(pump_until([&] { return reader_started->load(std::memory_order_acquire); }));
        cancel->do_callback();
        REQUIRE(pump_until([&] { return std::string_view(status->label()).find("cancelled") != std::string_view::npos; }));
        CHECK(items->size() == 0);
        CHECK(analyze->active());
        CHECK_FALSE(cancel->active());
    }
}
