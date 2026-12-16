// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/exact_duplicate_finder_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::ExactDuplicateFileReview;
using nudglet::diagnostics::ExactDuplicateFinderOptions;
using nudglet::diagnostics::ExactDuplicateFinderReport;
using nudglet::diagnostics::ExactDuplicateGroupReview;
using nudglet::desktop::ExactDuplicateFinderWorkspace;
using nudglet::desktop::ExactDuplicateFinderWorkspaceDependencies;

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
void collect_widgets(Fl_Group& group, std::vector<WidgetType*>& output) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<WidgetType*>(child)) output.push_back(match);
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) collect_widgets(*nested, output);
    }
}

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

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic_uint64_t sequence{};
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = std::filesystem::temp_directory_path() /
                ("nudglet-exact-duplicate-workspace-" + std::to_string(stamp) + "-" +
                 std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) return;
        }
        throw std::runtime_error("could not reserve a unique exact duplicate workspace fixture directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] ExactDuplicateFinderReport review_report(std::size_t group_count = 20U,
                                                        std::size_t first_group_file_count = 25U) {
    ExactDuplicateFinderReport report;
    report.directory_entries_visited = 64U;
    report.directories_seen = 4U;
    report.regular_files_seen = group_count * 2U + first_group_file_count - 2U;
    report.candidate_files_hashed = report.regular_files_seen;
    report.duplicate_file_count = report.regular_files_seen;
    report.exact_comparisons = group_count;
    report.content_bytes_read = report.regular_files_seen * 7U;
    report.duplicate_bytes_reclaimable = report.regular_files_seen * 7U;
    report.result_bytes = 4096U;

    for (std::size_t group_index = 0U; group_index < group_count; ++group_index) {
        ExactDuplicateGroupReview group;
        group.sha256 = std::string(63U, 'a');
        group.sha256.push_back(static_cast<char>('0' + (group_index % 10U)));
        group.size_bytes = 7U;
        const std::size_t member_count = group_index == 0U ? first_group_file_count : 2U;
        for (std::size_t file_index = 0U; file_index < member_count; ++file_index) {
            group.files.push_back(ExactDuplicateFileReview{
                "relative-group-" + std::to_string(group_index + 1U) + "-copy-" +
                    std::to_string(file_index + 1U) + ".bin",
                7U});
        }
        report.groups.push_back(std::move(group));
    }
    return report;
}

struct Harness final {
    explicit Harness(ExactDuplicateFinderWorkspaceDependencies dependencies)
        : tabs(0, 0, 1200, 1000),
          workspace(std::make_unique<ExactDuplicateFinderWorkspace>(tabs, std::move(dependencies))) {
        REQUIRE(tabs.children() == 1);
        page = dynamic_cast<Fl_Group*>(tabs.child(0));
        REQUIRE(page != nullptr);
    }

    void choose_directory() {
        auto* browse = find_widget<Fl_Button>(*page, "Choose directory");
        REQUIRE(browse != nullptr);
        browse->do_callback();
    }

    void start_scan() {
        auto* scan = find_widget<Fl_Button>(*page, "Find exact duplicates");
        REQUIRE(scan != nullptr);
        scan->do_callback();
    }

    [[nodiscard]] bool wait_for_idle() {
        auto* scan = find_widget<Fl_Button>(*page, "Find exact duplicates");
        return scan != nullptr && pump_until([&] { return scan->active(); });
    }

    [[nodiscard]] std::string visible_result_text() const {
        std::string output;
        std::vector<Fl_Box*> boxes;
        collect_widgets(*page, boxes);
        for (const auto* box : boxes) {
            if (box->label() != nullptr) output.append(box->label()).push_back('\n');
        }
        std::vector<Fl_Multiline_Input*> details;
        collect_widgets(*page, details);
        for (const auto* detail : details) {
            if (detail->value() != nullptr) output.append(detail->value()).push_back('\n');
        }
        std::vector<Fl_Hold_Browser*> browsers;
        collect_widgets(*page, browsers);
        for (const auto* browser : browsers) {
            for (int row = 1; row <= browser->size(); ++row) {
                const char* line = browser->text(row);
                if (line != nullptr) output.append(line).push_back('\n');
            }
        }
        return output;
    }

    Fl_Tabs tabs;
    std::unique_ptr<ExactDuplicateFinderWorkspace> workspace;
    Fl_Group* page{};
};

TEST_CASE("Exact Duplicate Finder desktop injects local review, pages all matches, and exports a bounded report") {
    TemporaryDirectory temporary;
    const auto root = temporary.path() / "PRIVATE_DUPLICATE_SCAN_ROOT";
    const auto output = temporary.path() / "review.json";
    std::filesystem::create_directories(root);

    std::atomic_size_t chooser_calls{};
    std::atomic_size_t analyzer_calls{};
    std::atomic_size_t observed_depth{};
    std::atomic_bool observed_root{};
    ExactDuplicateFinderWorkspaceDependencies dependencies;
    dependencies.choose_directory = [&](std::string&) {
        chooser_calls.fetch_add(1U, std::memory_order_relaxed);
        return std::optional<std::filesystem::path>(root);
    };
    dependencies.choose_report_destination = [&](std::string&) {
        return std::optional<std::filesystem::path>(output);
    };
    dependencies.analyze = [&](const std::filesystem::path& selected_root,
                               const ExactDuplicateFinderOptions& options,
                               std::stop_token) -> OperationResult<ExactDuplicateFinderReport> {
        observed_root.store(selected_root == root, std::memory_order_relaxed);
        observed_depth.store(options.maximum_depth, std::memory_order_relaxed);
        analyzer_calls.fetch_add(1U, std::memory_order_release);
        return review_report();
    };

    Harness harness(std::move(dependencies));
    harness.choose_directory();
    REQUIRE(chooser_calls.load(std::memory_order_relaxed) == 1U);
    harness.start_scan();
    REQUIRE(harness.wait_for_idle());
    REQUIRE(analyzer_calls.load(std::memory_order_acquire) == 1U);
    CHECK(observed_root.load(std::memory_order_relaxed));
    CHECK(observed_depth.load(std::memory_order_relaxed) == 64U);

    auto* group_status = find_widget<Fl_Box>(*harness.page, "Groups 1");
    REQUIRE(group_status != nullptr);
    CHECK(std::string_view(group_status->label()).find("of 20") != std::string_view::npos);
    auto* file_status = find_widget<Fl_Box>(*harness.page, "Files 1");
    REQUIRE(file_status != nullptr);
    CHECK(std::string_view(file_status->label()).find("of 25") != std::string_view::npos);
    auto* next_files = find_widget<Fl_Button>(*harness.page, "Next files");
    REQUIRE(next_files != nullptr);
    CHECK(next_files->active());
    next_files->do_callback();
    CHECK(std::string_view(file_status->label()).find("Files 25–25 of 25") != std::string_view::npos);

    auto* next_groups = find_widget<Fl_Button>(*harness.page, "Next groups");
    REQUIRE(next_groups != nullptr);
    CHECK(next_groups->active());
    next_groups->do_callback();
    CHECK(std::string_view(group_status->label()).find("Groups 19–20 of 20") != std::string_view::npos);

    const auto visible = harness.visible_result_text();
    CHECK(visible.find("relative-group-19-copy-1.bin") != std::string::npos);
    CHECK(visible.find("SHA-256") != std::string::npos);
    CHECK(visible.find("PRIVATE_DUPLICATE_SCAN_ROOT") == std::string::npos);
    CHECK(visible.find("PRIVATE_FILE_CONTENT_MARKER") == std::string::npos);

    auto* export_button = find_widget<Fl_Button>(*harness.page, "Export JSON report");
    REQUIRE(export_button != nullptr);
    export_button->do_callback();
    REQUIRE(std::filesystem::exists(output));
    std::ifstream report_file(output, std::ios::binary);
    REQUIRE(report_file.good());
    const std::string exported((std::istreambuf_iterator<char>(report_file)),
                               std::istreambuf_iterator<char>());
    CHECK(exported.find("\"review_only\": true") != std::string::npos);
    CHECK(exported.find("SHA-256 followed by streaming byte-for-byte confirmation") != std::string::npos);
    CHECK(exported.find("relative-group-1-copy-1.bin") != std::string::npos);
    CHECK(exported.find("PRIVATE_DUPLICATE_SCAN_ROOT") == std::string::npos);
    CHECK(exported.find("automatic_deletion\": false") != std::string::npos);

    export_button->do_callback();
    std::ifstream unchanged_file(output, std::ios::binary);
    const std::string unchanged((std::istreambuf_iterator<char>(unchanged_file)),
                                std::istreambuf_iterator<char>());
    CHECK(unchanged == exported);
    CHECK(harness.visible_result_text().find("already exists") != std::string::npos);

    std::vector<Fl_Input*> inputs;
    collect_widgets(*harness.page, inputs);
    // 1 root picker + 6 numeric limits + the details view, which is an Fl_Multiline_Input
    // and therefore also matches Fl_Input.
    REQUIRE(inputs.size() == 8U);
    inputs[1]->value("63");
    inputs[1]->do_callback();
    const auto invalidated = harness.visible_result_text();
    CHECK(invalidated.find("previous report was cleared") != std::string::npos);
    CHECK(invalidated.find("relative-group-") == std::string::npos);
}

TEST_CASE("Exact Duplicate Finder desktop validates scan limits and keeps error paths private") {
    TemporaryDirectory temporary;
    const auto root = temporary.path() / "PRIVATE_DUPLICATE_ERROR_ROOT";
    std::filesystem::create_directories(root);
    std::atomic_size_t analyzer_calls{};
    ExactDuplicateFinderWorkspaceDependencies dependencies;
    dependencies.choose_directory = [root](std::string&) {
        return std::optional<std::filesystem::path>(root);
    };
    dependencies.analyze = [&](const std::filesystem::path&, const ExactDuplicateFinderOptions&,
                               std::stop_token) -> OperationResult<ExactDuplicateFinderReport> {
        analyzer_calls.fetch_add(1U, std::memory_order_relaxed);
        return OperationError{OperationErrorCode::io_error,
                              "PRIVATE_DUPLICATE_ERROR_ROOT\\private-file.bin PRIVATE_CONTENT_MARKER"};
    };

    Harness harness(std::move(dependencies));
    harness.choose_directory();
    std::vector<Fl_Input*> inputs;
    collect_widgets(*harness.page, inputs);
    REQUIRE(inputs.size() == 8U);
    inputs[1]->value("0");
    inputs[1]->do_callback();
    harness.start_scan();
    CHECK(analyzer_calls.load(std::memory_order_relaxed) == 0U);
    CHECK(harness.visible_result_text().find("1 through 128") != std::string::npos);

    inputs[1]->value("1");
    inputs[1]->do_callback();
    harness.start_scan();
    REQUIRE(harness.wait_for_idle());
    CHECK(analyzer_calls.load(std::memory_order_relaxed) == 1U);
    const auto visible = harness.visible_result_text();
    CHECK(visible.find("could not be read completely") != std::string::npos);
    CHECK(visible.find("PRIVATE_DUPLICATE_ERROR_ROOT") == std::string::npos);
    CHECK(visible.find("PRIVATE_CONTENT_MARKER") == std::string::npos);
    CHECK(visible.find("No partial results are shown as a completed report") != std::string::npos);
}

TEST_CASE("Exact Duplicate Finder desktop discards late scan results after cancellation") {
    TemporaryDirectory temporary;
    const auto root = temporary.path() / "cancel-root";
    std::filesystem::create_directories(root);
    std::atomic_bool analyzer_started{};
    ExactDuplicateFinderWorkspaceDependencies dependencies;
    dependencies.choose_directory = [root](std::string&) {
        return std::optional<std::filesystem::path>(root);
    };
    dependencies.analyze = [&](const std::filesystem::path&, const ExactDuplicateFinderOptions&,
                               std::stop_token cancellation) -> OperationResult<ExactDuplicateFinderReport> {
        analyzer_started.store(true, std::memory_order_release);
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return review_report(1U, 2U);
    };

    Harness harness(std::move(dependencies));
    harness.choose_directory();
    harness.start_scan();
    REQUIRE(pump_until([&] { return analyzer_started.load(std::memory_order_acquire); }));
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel scan");
    REQUIRE(cancel != nullptr);
    cancel->do_callback();
    REQUIRE(harness.wait_for_idle());
    const auto visible = harness.visible_result_text();
    CHECK(visible.find("No partial results are shown as a completed report") != std::string::npos);
    CHECK(visible.find("relative-group-") == std::string::npos);
    CHECK(visible.find("No complete report available") != std::string::npos);
}

} // namespace
