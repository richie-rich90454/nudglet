// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/drive_preflight_workspace.h"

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

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <vector>

namespace {

namespace diagnostics = nudglet::diagnostics;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::desktop::DrivePreflightWorkspace;
using nudglet::desktop::DrivePreflightWorkspaceDependencies;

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

template <typename WidgetType>
WidgetType* find_widget_at_y(Fl_Group& group, int expected_y) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child); match != nullptr && match->y() == expected_y) {
            return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* match = find_widget_at_y<WidgetType>(*nested, expected_y); match != nullptr) return match;
        }
    }
    return nullptr;
}

template <typename WidgetType>
void collect_widgets(Fl_Group& group, std::vector<WidgetType*>& output) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child)) output.push_back(match);
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) collect_widgets(*nested, output);
    }
}

Fl_Group& workspace_page(Fl_Tabs& tabs) {
    REQUIRE(tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(tabs.child(0));
    REQUIRE(page != nullptr);
    return *page;
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto base = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-drive-preflight-ui-" + std::to_string(stamp) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create drive preflight fixture", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique drive preflight fixture");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

template <typename Predicate>
bool pump_until(Predicate predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        Fl::wait(0.01);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return predicate();
}

struct Script final {
    // 0 returns a deterministic report, 1 waits for cancellation, 2 returns a scripted error.
    std::atomic<int> mode{};
    std::atomic<int> source_picker_calls{};
    std::atomic<int> destination_picker_calls{};
    std::atomic<int> preflight_calls{};
    std::atomic<bool> preflight_started{};
    std::mutex observed_mutex;
    std::filesystem::path observed_root;
    diagnostics::DrivePreflightOptions observed_options;
};

[[nodiscard]] diagnostics::DrivePreflightReport make_report(
    const diagnostics::DrivePreflightOptions& options) {
    diagnostics::DrivePreflightReport report;
    report.target = options.target;
    report.files_scanned = 2U;
    report.directories_scanned = 1U;
    report.entries_scanned = 3U;
    report.destination_path_selected = !options.destination_path.empty();
    report.source_filesystem.filesystem_type = "ext4";
    report.source_filesystem.filesystem_type_known = true;
    report.source_filesystem.features.push_back({
        "case_sensitive_names", diagnostics::DriveFeatureState::present,
        "The mounted source distinguishes names by case."});
    if (report.destination_path_selected) {
        report.destination_filesystem.filesystem_type = "vfat";
        report.destination_filesystem.filesystem_type_known = true;
        report.destination_filesystem.features.push_back({
            "case_sensitive_names", diagnostics::DriveFeatureState::unsupported,
            "Case-distinct names may collide on this destination."});
    }
    report.issues.push_back({
        "folder/large.bin", "fat32_file_too_large",
        "File exceeds the configured FAT32 maximum size.", diagnostics::IssueSeverity::error});
    report.issues.push_back({
        "folder/trailing. ", "invalid_filename_character",
        "The destination profile does not support this filename.", diagnostics::IssueSeverity::warning});
    report.limitations.push_back("Mounted-volume feature evidence is platform dependent.");
    return report;
}

class DrivePreflightHarness final {
public:
    DrivePreflightHarness()
        : tabs(0, 0, 1200, 900), source_path(directory.path() / "source"),
          destination_path(directory.path() / "destination"), script(std::make_shared<Script>()) {
        std::filesystem::create_directory(source_path);
        std::filesystem::create_directory(destination_path);

        DrivePreflightWorkspaceDependencies dependencies;
        const auto source = source_path;
        const auto destination = destination_path;
        const auto shared_script = script;
        dependencies.choose_source = [shared_script, source](std::string&) {
            shared_script->source_picker_calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(source);
        };
        dependencies.choose_destination = [shared_script, destination](std::string&) {
            shared_script->destination_picker_calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(destination);
        };
        dependencies.preflight = [shared_script](const std::filesystem::path& root,
                                                  const diagnostics::DrivePreflightOptions& options,
                                                  std::stop_token cancellation)
            -> nudglet::OperationResult<diagnostics::DrivePreflightReport> {
            shared_script->preflight_calls.fetch_add(1, std::memory_order_relaxed);
            {
                std::lock_guard lock(shared_script->observed_mutex);
                shared_script->observed_root = root;
                shared_script->observed_options = options;
            }
            shared_script->preflight_started.store(true, std::memory_order_release);
            const int mode = shared_script->mode.load(std::memory_order_relaxed);
            if (mode == 1) {
                while (!cancellation.stop_requested()) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(1));
                }
                return OperationError{OperationErrorCode::cancelled, "scripted scan cancellation"};
            }
            if (mode == 2) {
                return OperationError{OperationErrorCode::io_error, "scripted scan failure"};
            }
            return make_report(options);
        };

        workspace = std::make_unique<DrivePreflightWorkspace>(tabs, std::move(dependencies));
        page = &workspace_page(tabs);
    }

    void choose_directories() {
        auto* source_button = find_widget<Fl_Button>(*page, "Choose source");
        auto* destination_button = find_widget<Fl_Button>(*page, "Choose destination");
        REQUIRE(source_button != nullptr);
        REQUIRE(destination_button != nullptr);
        source_button->do_callback();
        destination_button->do_callback();
        REQUIRE(script->source_picker_calls.load(std::memory_order_relaxed) == 1);
        REQUIRE(script->destination_picker_calls.load(std::memory_order_relaxed) == 1);
    }

    void run_and_wait() {
        auto* scan = find_widget<Fl_Button>(*page, "Run read-only preflight");
        auto* cancel = find_widget<Fl_Button>(*page, "Cancel scan");
        REQUIRE(scan != nullptr);
        REQUIRE(cancel != nullptr);
        const int expected = script->preflight_calls.load(std::memory_order_relaxed) + 1;
        script->preflight_started.store(false, std::memory_order_release);
        scan->do_callback();
        REQUIRE(pump_until([&] {
            return script->preflight_calls.load(std::memory_order_relaxed) >= expected && !cancel->active();
        }));
    }

    TemporaryDirectory directory;
    Fl_Tabs tabs;
    std::filesystem::path source_path;
    std::filesystem::path destination_path;
    std::shared_ptr<Script> script;
    std::unique_ptr<DrivePreflightWorkspace> workspace;
    Fl_Group* page{};
};

} // namespace

TEST_CASE("Drive Preflight validates bounded target settings and presents relative findings with private filesystem evidence") {
    DrivePreflightHarness harness;
    harness.choose_directories();

    auto* target = find_widget<Fl_Choice>(*harness.page);
    auto* scan = find_widget<Fl_Button>(*harness.page, "Run read-only preflight");
    auto* status = find_widget_at_y<Fl_Box>(*harness.page, harness.page->y() + 270);
    auto* summary = find_widget_at_y<Fl_Box>(*harness.page, harness.page->y() + 308);
    auto* coverage = find_widget_at_y<Fl_Multiline_Input>(*harness.page, harness.page->y() + 367);
    auto* findings = find_widget<Fl_Hold_Browser>(*harness.page);
    auto* details = find_widget_at_y<Fl_Multiline_Input>(*harness.page, harness.page->y() + 642);
    REQUIRE(target != nullptr);
    REQUIRE(scan != nullptr);
    REQUIRE(status != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(coverage != nullptr);
    REQUIRE(findings != nullptr);
    REQUIRE(details != nullptr);

    std::vector<Fl_Input*> inputs;
    collect_widgets(*harness.page, inputs);
    auto input_with_value = [&inputs](std::string_view expected) -> Fl_Input* {
        const auto found = std::find_if(inputs.begin(), inputs.end(), [expected](const Fl_Input* input) {
            return input->value() != nullptr && std::string_view(input->value()) == expected;
        });
        return found == inputs.end() ? nullptr : *found;
    };
    auto* file_size = input_with_value("4294967295");
    auto* entry_limit = input_with_value("50000");
    auto* path_limit = input_with_value("0");
    REQUIRE(file_size != nullptr);
    REQUIRE(entry_limit != nullptr);
    REQUIRE(path_limit != nullptr);

    target->value(3); // FAT32 profile.
    target->do_callback();
    file_size->value("4294967296");
    scan->do_callback();
    CHECK(harness.script->preflight_calls.load(std::memory_order_relaxed) == 0);
    REQUIRE(status->label() != nullptr);
    CHECK(std::string_view(status->label()).find("FAT32 file size") != std::string_view::npos);

    file_size->value("4294967295");
    entry_limit->value("250001");
    scan->do_callback();
    CHECK(harness.script->preflight_calls.load(std::memory_order_relaxed) == 0);
    REQUIRE(status->label() != nullptr);
    CHECK(std::string_view(status->label()).find("Entry scan limit") != std::string_view::npos);

    entry_limit->value("250000");
    path_limit->value("32768");
    harness.run_and_wait();
    CHECK(harness.script->preflight_calls.load(std::memory_order_relaxed) == 1);
    {
        std::lock_guard lock(harness.script->observed_mutex);
        CHECK(harness.script->observed_root == harness.source_path);
        CHECK(harness.script->observed_options.target == diagnostics::DriveTarget::fat32);
        CHECK(harness.script->observed_options.max_file_size == 4'294'967'295ULL);
        CHECK(harness.script->observed_options.max_entries == 250'000U);
        CHECK(harness.script->observed_options.max_path_length == 32'768U);
        CHECK(harness.script->observed_options.destination_path == harness.destination_path);
    }

    REQUIRE(summary->label() != nullptr);
    CHECK(std::string_view(summary->label()).find("Target: fat32") != std::string_view::npos);
    CHECK(std::string_view(summary->label()).find("Destination volume: vfat") != std::string_view::npos);
    REQUIRE(coverage->value() != nullptr);
    const std::string_view coverage_text(coverage->value());
    CHECK(coverage_text.find("Source filesystem: ext4") != std::string_view::npos);
    CHECK(coverage_text.find("case_sensitive_names: present") != std::string_view::npos);
    CHECK(coverage_text.find("Destination filesystem: vfat") != std::string_view::npos);
    CHECK(coverage_text.find("case_sensitive_names: unsupported") != std::string_view::npos);
    CHECK(coverage_text.find(harness.source_path.string()) == std::string_view::npos);
    CHECK(coverage_text.find(harness.destination_path.string()) == std::string_view::npos);
    REQUIRE(findings->size() == 2);
    REQUIRE(findings->text(1) != nullptr);
    CHECK(std::string_view(findings->text(1)).find("folder/large.bin") != std::string_view::npos);
    CHECK(std::string_view(findings->text(1)).find("fat32_file_too_large") != std::string_view::npos);
    CHECK(std::string_view(findings->text(1)).find(harness.source_path.string()) == std::string_view::npos);
    findings->value(1);
    findings->do_callback();
    REQUIRE(details->value() != nullptr);
    CHECK(std::string_view(details->value()).find("folder/large.bin") != std::string_view::npos);
    CHECK(std::string_view(details->value()).find("configured FAT32 maximum size") != std::string_view::npos);
    CHECK(std::string_view(details->value()).find(harness.source_path.string()) == std::string_view::npos);

    target->value(2); // Changing the profile invalidates the old report.
    target->do_callback();
    CHECK(findings->size() == 0);
    CHECK(std::string_view(coverage->value()).find("previous coverage report was cleared") != std::string_view::npos);
    REQUIRE(summary->label() != nullptr);
    CHECK(std::string_view(summary->label()).find("settings changed") != std::string_view::npos);
}

TEST_CASE("Drive Preflight shows scan errors and cancellation without presenting a partial report") {
    DrivePreflightHarness harness;
    harness.choose_directories();
    auto* scan = find_widget<Fl_Button>(*harness.page, "Run read-only preflight");
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel scan");
    auto* status = find_widget_at_y<Fl_Box>(*harness.page, harness.page->y() + 270);
    auto* summary = find_widget_at_y<Fl_Box>(*harness.page, harness.page->y() + 308);
    auto* coverage = find_widget_at_y<Fl_Multiline_Input>(*harness.page, harness.page->y() + 367);
    auto* findings = find_widget<Fl_Browser>(*harness.page);
    auto* details = find_widget_at_y<Fl_Multiline_Input>(*harness.page, harness.page->y() + 642);
    REQUIRE(scan != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(status != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(coverage != nullptr);
    REQUIRE(findings != nullptr);
    REQUIRE(details != nullptr);

    harness.script->mode.store(2, std::memory_order_relaxed);
    harness.run_and_wait();
    CHECK(findings->size() == 0);
    REQUIRE(status->label() != nullptr);
    CHECK(std::string_view(status->label()).find("Preflight incomplete") != std::string_view::npos);
    REQUIRE(summary->label() != nullptr);
    CHECK(std::string_view(summary->label()).find("No complete report") != std::string_view::npos);
    CHECK(std::string_view(coverage->value()).find("No complete coverage report") != std::string_view::npos);
    CHECK(std::string_view(details->value()).find("io_error: scripted scan failure") != std::string_view::npos);
    CHECK(std::string_view(details->value()).find("No partial findings") != std::string_view::npos);

    harness.script->mode.store(1, std::memory_order_relaxed);
    harness.script->preflight_started.store(false, std::memory_order_release);
    scan->do_callback();
    REQUIRE(pump_until([&] { return harness.script->preflight_started.load(std::memory_order_acquire); }));
    cancel->do_callback();
    REQUIRE(pump_until([&] { return !cancel->active(); }));
    CHECK(findings->size() == 0);
    REQUIRE(status->label() != nullptr);
    CHECK(std::string_view(status->label()).find("Preflight incomplete") != std::string_view::npos);
    CHECK(std::string_view(details->value()).find("cancelled:") != std::string_view::npos);
    CHECK(std::string_view(details->value()).find("No partial findings") != std::string_view::npos);
    CHECK(std::string_view(summary->label()).find("No complete report") != std::string_view::npos);
}

