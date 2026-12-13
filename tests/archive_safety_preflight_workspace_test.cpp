// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/archive_safety_preflight_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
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
    const int expected_y = group.y() + 160;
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

[[nodiscard]] nudglet::diagnostics::ArchiveSafetyPreflightReport make_report() {
    using namespace nudglet::diagnostics;
    ArchiveSafetyPreflightReport report;
    report.format_name = "zip";
    report.archive_bytes = 2U;
    report.entries_scanned = 45U;
    report.total_declared_bytes = 128U;
    report.total_verified_bytes = 128U;
    report.archive_expansion_ratio = 64.0;
    report.integrity_verified = true;
    report.safe_to_extract = false;
    for (std::size_t index = 0; index < 45U; ++index) {
        ArchiveSafetyFinding finding;
        finding.code = "unsafe_path";
        finding.message = "The archive member path needs review.";
        finding.severity = ArchiveSafetySeverity::warning;
        finding.entry_index = index;
        finding.path = index == 0U ? "folder/\xE2\x80\xAEname.txt" : "folder/entry-" + std::to_string(index);
        report.findings.push_back(std::move(finding));
    }
    return report;
}

} // namespace

TEST_CASE("Archive Safety workspace reviews bounded local bytes and invalidates changed settings") {
    const auto selected_path = std::filesystem::temp_directory_path() / "private archive.zip";
    auto picker_called = std::make_shared<std::atomic<bool>>(false);
    auto reader_called = std::make_shared<std::atomic<bool>>(false);
    auto preflight_called = std::make_shared<std::atomic<bool>>(false);
    nudglet::desktop::ArchiveSafetyPreflightWorkspaceDependencies dependencies;
    dependencies.choose_archive = [selected_path, picker_called](std::string&) {
        picker_called->store(true, std::memory_order_release);
        return std::optional<std::filesystem::path>{selected_path};
    };
    dependencies.read_archive = [selected_path, reader_called](const std::filesystem::path& path,
                                                               std::size_t maximum_bytes,
                                                               std::stop_token cancellation)
        -> nudglet::OperationResult<std::vector<std::byte>> {
        reader_called->store(path == selected_path && maximum_bytes ==
            nudglet::diagnostics::kArchiveInspectorMaximumInputBytes && !cancellation.stop_requested(),
            std::memory_order_release);
        return std::vector<std::byte>{std::byte{0x50}, std::byte{0x4b}};
    };
    dependencies.preflight = [preflight_called](std::span<const std::byte> bytes,
        const nudglet::diagnostics::ArchiveSafetyPreflightOptions& options, std::stop_token cancellation)
        -> nudglet::OperationResult<nudglet::diagnostics::ArchiveSafetyPreflightReport> {
        preflight_called->store(bytes.size() == 2U && options.archive.maximum_entries > 0U &&
                                !cancellation.stop_requested(), std::memory_order_release);
        return make_report();
    };

    Fl_Tabs tabs(0, 0, 1200, 900);
    nudglet::desktop::ArchiveSafetyPreflightWorkspace workspace(tabs, std::move(dependencies));
    auto& page = make_workspace_page(tabs);
    auto* choose = find_widget<Fl_Button>(page, "Choose archive");
    auto* analyze = find_widget<Fl_Button>(page, "Run safety review");
    auto* cancel = find_widget<Fl_Button>(page, "Cancel");
    auto* next = find_widget<Fl_Button>(page, "Next");
    auto* previous = find_widget<Fl_Button>(page, "Previous");
    auto* findings = find_widget<Fl_Browser>(page);
    auto* summary = find_widget<Fl_Multiline_Output>(page);
    auto* entries_limit = find_widget<Fl_Int_Input>(page);
    auto* status = find_status(page);
    REQUIRE(choose != nullptr);
    REQUIRE(analyze != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(next != nullptr);
    REQUIRE(previous != nullptr);
    REQUIRE(findings != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(entries_limit != nullptr);
    REQUIRE(status != nullptr);

    choose->do_callback();
    CHECK(picker_called->load(std::memory_order_acquire));
    analyze->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Safety review completed") != std::string_view::npos; }));
    CHECK(reader_called->load(std::memory_order_acquire));
    CHECK(preflight_called->load(std::memory_order_acquire));
    REQUIRE(findings->size() == 40);
    CHECK(next->active());
    CHECK(std::string_view(findings->text(1)).find("\\u202E") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("unsafe to extract") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("integrity") == std::string_view::npos);

    next->do_callback();
    CHECK(findings->size() == 5);
    CHECK(previous->active());
    entries_limit->value("25");
    entries_limit->do_callback();
    CHECK(findings->size() == 0);
    CHECK(std::string_view(summary->value()).find("Settings changed") != std::string_view::npos);
    CHECK(std::string_view(status->label()).find("Settings changed") != std::string_view::npos);
}

TEST_CASE("Archive Safety workspace discards read errors and cancellation results") {
    const auto selected_path = std::filesystem::temp_directory_path() / "injected archive.zip";

    SECTION("read errors return to idle without publishing findings") {
        nudglet::desktop::ArchiveSafetyPreflightWorkspaceDependencies dependencies;
        dependencies.choose_archive = [selected_path](std::string&) {
            return std::optional<std::filesystem::path>{selected_path};
        };
        dependencies.read_archive = [](const std::filesystem::path&, std::size_t, std::stop_token)
            -> nudglet::OperationResult<std::vector<std::byte>> {
            return nudglet::OperationError{nudglet::OperationErrorCode::io_error, "Scripted archive read failure."};
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        nudglet::desktop::ArchiveSafetyPreflightWorkspace workspace(tabs, std::move(dependencies));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Choose archive");
        auto* analyze = find_widget<Fl_Button>(page, "Run safety review");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel");
        auto* findings = find_widget<Fl_Browser>(page);
        auto* summary = find_widget<Fl_Multiline_Output>(page);
        auto* status = find_status(page);
        REQUIRE(choose != nullptr);
        REQUIRE(analyze != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(findings != nullptr);
        REQUIRE(summary != nullptr);
        REQUIRE(status != nullptr);
        choose->do_callback();
        analyze->do_callback();
        REQUIRE(pump_until([&] { return std::string_view(summary->value()).find("Scripted archive read failure") != std::string_view::npos; }));
        CHECK(findings->size() == 0);
        CHECK(analyze->active());
        CHECK_FALSE(cancel->active());
    }

    SECTION("cancellation while reading discards any report") {
        using namespace std::chrono_literals;
        auto reader_started = std::make_shared<std::atomic<bool>>(false);
        nudglet::desktop::ArchiveSafetyPreflightWorkspaceDependencies dependencies;
        dependencies.choose_archive = [selected_path](std::string&) {
            return std::optional<std::filesystem::path>{selected_path};
        };
        dependencies.read_archive = [reader_started](const std::filesystem::path&, std::size_t,
                                                      std::stop_token cancellation)
            -> nudglet::OperationResult<std::vector<std::byte>> {
            reader_started->store(true, std::memory_order_release);
            while (!cancellation.stop_requested()) std::this_thread::sleep_for(1ms);
            return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "Scripted cancellation."};
        };
        Fl_Tabs tabs(0, 0, 1200, 900);
        nudglet::desktop::ArchiveSafetyPreflightWorkspace workspace(tabs, std::move(dependencies));
        auto& page = make_workspace_page(tabs);
        auto* choose = find_widget<Fl_Button>(page, "Choose archive");
        auto* analyze = find_widget<Fl_Button>(page, "Run safety review");
        auto* cancel = find_widget<Fl_Button>(page, "Cancel");
        auto* findings = find_widget<Fl_Browser>(page);
        auto* status = find_status(page);
        REQUIRE(choose != nullptr);
        REQUIRE(analyze != nullptr);
        REQUIRE(cancel != nullptr);
        REQUIRE(findings != nullptr);
        REQUIRE(status != nullptr);
        choose->do_callback();
        analyze->do_callback();
        REQUIRE(pump_until([&] { return reader_started->load(std::memory_order_acquire); }));
        cancel->do_callback();
        REQUIRE(pump_until([&] { return std::string_view(status->label()).find("Review cancelled") != std::string_view::npos; }));
        CHECK(findings->size() == 0);
        CHECK(analyze->active());
        CHECK_FALSE(cancel->active());
    }
}
