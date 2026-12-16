// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/file_folder_content_diff_workspace.h"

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
using nudglet::diagnostics::FileFolderDiffChange;
using nudglet::diagnostics::FileFolderDiffEntryType;
using nudglet::diagnostics::FileFolderDiffKind;
using nudglet::diagnostics::FileFolderDiffMetadataField;
using nudglet::diagnostics::FileFolderDiffOptions;
using nudglet::diagnostics::FileFolderDiffReport;
using nudglet::diagnostics::compare_file_folder_trees;
using nudglet::desktop::FileFolderContentDiffWorkspace;
using nudglet::desktop::FileFolderContentDiffWorkspaceDependencies;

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
        const auto base = std::filesystem::temp_directory_path();
        for (std::size_t attempt = 0U; attempt < 100U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = base / ("nudglet-file-folder-diff-workspace-" + std::to_string(stamp) + "-" +
                            std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
            std::error_code error;
            if (std::filesystem::create_directories(path_, error)) return;
        }
        throw std::runtime_error("could not reserve a unique file and folder diff fixture directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

    void write(const std::filesystem::path& tree, std::string_view relative, std::string_view bytes) const {
        const auto destination = path_ / tree / std::filesystem::u8path(std::string(relative));
        std::filesystem::create_directories(destination.parent_path());
        std::ofstream output(destination, std::ios::binary);
        if (!output) throw std::runtime_error("could not create a file and folder diff fixture");
        output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!output) throw std::runtime_error("could not finish a file and folder diff fixture");
    }

private:
    std::filesystem::path path_;
};

[[nodiscard]] FileFolderDiffReport one_change_report(FileFolderDiffEntryType type = FileFolderDiffEntryType::file) {
    FileFolderDiffReport report;
    report.left_entry_count = 1U;
    report.right_entry_count = 1U;
    report.left_file_count = type == FileFolderDiffEntryType::file ? 1U : 0U;
    report.right_file_count = report.left_file_count;
    report.left_symbolic_link_count = type == FileFolderDiffEntryType::symbolic_link ? 1U : 0U;
    report.right_symbolic_link_count = report.left_symbolic_link_count;
    report.changed_count = 1U;
    report.content_bytes_read = 42U;
    report.result_bytes = sizeof(FileFolderDiffReport) + sizeof(FileFolderDiffChange) + 24U;
    FileFolderDiffChange change;
    change.kind = FileFolderDiffKind::changed;
    change.entry_type = type;
    change.path = type == FileFolderDiffEntryType::symbolic_link
        ? "link-" "\xE2\x80\xAE" "entry"
        : "relative-file.txt";
    change.contents_changed = type == FileFolderDiffEntryType::file;
    if (type == FileFolderDiffEntryType::symbolic_link) {
        change.metadata_changes.push_back(FileFolderDiffMetadataField::link_target);
    } else {
        change.metadata_changes.push_back(FileFolderDiffMetadataField::size);
    }
    report.changes.push_back(std::move(change));
    return report;
}

struct Harness final {
    explicit Harness(FileFolderContentDiffWorkspaceDependencies dependencies)
        : tabs(0, 0, 1200, 900), workspace(std::make_unique<FileFolderContentDiffWorkspace>(
              tabs, std::move(dependencies))) {
        REQUIRE(tabs.children() == 1);
        page = dynamic_cast<Fl_Group*>(tabs.child(0));
        REQUIRE(page != nullptr);
    }

    void choose_both() {
        std::vector<Fl_Button*> buttons;
        collect_widgets(*page, buttons);
        std::vector<Fl_Button*> browse;
        for (auto* button : buttons) {
            const char* label = button->label();
            if (label != nullptr && std::string_view(label).find("Browse") != std::string_view::npos) {
                browse.push_back(button);
            }
        }
        REQUIRE(browse.size() == 2U);
        browse[0]->do_callback();
        browse[1]->do_callback();
    }

    void start_comparison() {
        auto* compare = find_widget<Fl_Button>(*page, "Compare trees");
        REQUIRE(compare != nullptr);
        compare->do_callback();
    }

    [[nodiscard]] bool wait_for_idle() {
        auto* compare = find_widget<Fl_Button>(*page, "Compare trees");
        return compare != nullptr && pump_until([&] { return compare->active(); });
    }

    [[nodiscard]] std::string visible_text() const {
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
    std::unique_ptr<FileFolderContentDiffWorkspace> workspace;
    Fl_Group* page{};
};

TEST_CASE("File and Folder Diff desktop uses local directory pickers and keeps results path and content private") {
    TemporaryDirectory temporary;
    const auto left = temporary.path() / "PRIVATE_ROOT_MARKER_left";
    const auto right = temporary.path() / "PRIVATE_ROOT_MARKER_right";
    std::filesystem::create_directories(left);
    std::filesystem::create_directories(right);
    {
        std::ofstream left_file(left / "relative-file.txt", std::ios::binary);
        left_file << "PRIVATE_FILE_CONTENT_MARKER_before";
        std::ofstream right_file(right / "relative-file.txt", std::ios::binary);
        right_file << "PRIVATE_FILE_CONTENT_MARKER_after";
    }

    std::vector<bool> picker_sides;
    struct AnalyzerObservation final {
        std::atomic_bool called{};
        std::atomic_bool roots_match{};
        std::atomic_size_t maximum_depth{};
    };
    const auto observation = std::make_shared<AnalyzerObservation>();
    FileFolderContentDiffWorkspaceDependencies dependencies;
    dependencies.choose_directory = [&](bool left_tree, std::string&) {
        picker_sides.push_back(left_tree);
        return std::optional<std::filesystem::path>(left_tree ? left : right);
    };
    dependencies.analyze = [observation, left, right](const std::filesystem::path& selected_left,
                               const std::filesystem::path& selected_right,
                               const FileFolderDiffOptions& options, std::stop_token cancellation)
        -> OperationResult<FileFolderDiffReport> {
        observation->roots_match.store(selected_left == left && selected_right == right,
                                       std::memory_order_relaxed);
        observation->maximum_depth.store(options.maximum_depth, std::memory_order_relaxed);
        observation->called.store(true, std::memory_order_release);
        return compare_file_folder_trees(selected_left, selected_right, options, cancellation);
    };

    Harness harness(std::move(dependencies));
    harness.choose_both();
    REQUIRE(picker_sides == std::vector<bool>{true, false});
    harness.start_comparison();
    REQUIRE(harness.wait_for_idle());
    REQUIRE(observation->called.load(std::memory_order_acquire));
    CHECK(observation->roots_match.load(std::memory_order_relaxed));
    CHECK(observation->maximum_depth.load(std::memory_order_relaxed) == 48U);

    const auto visible = harness.visible_text();
    CHECK(visible.find("relative-file.txt") != std::string::npos);
    CHECK(visible.find("PRIVATE_ROOT_MARKER") == std::string::npos);
    CHECK(visible.find("PRIVATE_FILE_CONTENT_MARKER") == std::string::npos);
    CHECK(visible.find("fingerprint") == std::string::npos);
    CHECK(visible.find("absolute paths are not shown") != std::string::npos);
    CHECK(temporary.path().string().find("PRIVATE_ROOT_MARKER") == std::string::npos);
}

TEST_CASE("File and Folder Diff desktop enforces entered bounds and reports bounded traversal errors safely") {
    TemporaryDirectory temporary;
    const auto left = temporary.path() / "private-bounds-root-left";
    const auto right = temporary.path() / "private-bounds-root-right";
    std::filesystem::create_directories(left / "one" / "two");
    std::filesystem::create_directories(right);
    std::atomic_size_t analyzer_calls{};
    std::atomic_size_t observed_maximum_depth{};
    FileFolderContentDiffWorkspaceDependencies dependencies;
    dependencies.choose_directory = [left, right](bool left_tree, std::string&) {
        return std::optional<std::filesystem::path>(left_tree ? left : right);
    };
    dependencies.analyze = [&](const std::filesystem::path& selected_left,
                               const std::filesystem::path& selected_right,
                               const FileFolderDiffOptions& options, std::stop_token cancellation)
        -> OperationResult<FileFolderDiffReport> {
        analyzer_calls.fetch_add(1U, std::memory_order_relaxed);
        observed_maximum_depth.store(options.maximum_depth, std::memory_order_relaxed);
        return compare_file_folder_trees(selected_left, selected_right, options, cancellation);
    };

    Harness harness(std::move(dependencies));
    harness.choose_both();
    std::vector<Fl_Input*> inputs;
    collect_widgets(*harness.page, inputs);
    // 2 root pickers + 6 numeric limits + the read-only details view, which is an
    // Fl_Multiline_Input and therefore also matches Fl_Input.
    REQUIRE(inputs.size() == 9U);
    inputs[2]->value("65");
    inputs[2]->do_callback();
    harness.start_comparison();
    CHECK(analyzer_calls.load(std::memory_order_relaxed) == 0U);
    CHECK(harness.visible_text().find("supported maximum") != std::string::npos);

    inputs[2]->value("1");
    inputs[2]->do_callback();
    harness.start_comparison();
    REQUIRE(harness.wait_for_idle());
    CHECK(analyzer_calls.load(std::memory_order_relaxed) == 1U);
    CHECK(observed_maximum_depth.load(std::memory_order_relaxed) == 1U);
    const auto visible = harness.visible_text();
    CHECK(visible.find("configured bounds are valid") != std::string::npos);
    CHECK(visible.find("private-bounds-root") == std::string::npos);
}

TEST_CASE("File and Folder Diff desktop omits symlink targets and strips read errors containing paths") {
    TemporaryDirectory temporary;
    const auto left = temporary.path() / "left";
    const auto right = temporary.path() / "right";
    std::filesystem::create_directories(left);
    std::filesystem::create_directories(right);
    std::atomic_int analyzer_mode{};
    FileFolderContentDiffWorkspaceDependencies dependencies;
    dependencies.choose_directory = [left, right](bool left_tree, std::string&) {
        return std::optional<std::filesystem::path>(left_tree ? left : right);
    };
    dependencies.analyze = [&analyzer_mode](const std::filesystem::path&, const std::filesystem::path&,
                                             const FileFolderDiffOptions&, std::stop_token)
        -> OperationResult<FileFolderDiffReport> {
        if (analyzer_mode.load(std::memory_order_relaxed) == 0) {
            return one_change_report(FileFolderDiffEntryType::symbolic_link);
        }
        return OperationError{OperationErrorCode::io_error,
                              "PRIVATE_ROOT_MARKER\\private-directory\\read failure; PRIVATE_LINK_TARGET_MARKER"};
    };

    Harness harness(std::move(dependencies));
    harness.choose_both();
    harness.start_comparison();
    REQUIRE(harness.wait_for_idle());
    const auto symlink_report = harness.visible_text();
    CHECK(symlink_report.find("link-\\u202Eentry") != std::string::npos);
    CHECK(symlink_report.find("symbolic_link") != std::string::npos);
    CHECK(symlink_report.find("PRIVATE_LINK_TARGET_MARKER") == std::string::npos);
    CHECK(symlink_report.find(temporary.path().string()) == std::string::npos);

    analyzer_mode.store(1, std::memory_order_relaxed);
    harness.start_comparison();
    REQUIRE(harness.wait_for_idle());
    const auto failed_report = harness.visible_text();
    CHECK(failed_report.find("could not be read completely") != std::string::npos);
    CHECK(failed_report.find("PRIVATE_ROOT_MARKER") == std::string::npos);
    CHECK(failed_report.find("PRIVATE_LINK_TARGET_MARKER") == std::string::npos);
}

TEST_CASE("File and Folder Diff desktop discards cancellation results and invalidates completed reports") {
    TemporaryDirectory temporary;
    const auto left = temporary.path() / "left";
    const auto right = temporary.path() / "right";
    const auto alternate_left = temporary.path() / "alternate-left";
    std::filesystem::create_directories(left);
    std::filesystem::create_directories(right);
    std::filesystem::create_directories(alternate_left);
    std::atomic_bool analyzer_started{};
    std::atomic_bool block_for_cancel{true};
    FileFolderContentDiffWorkspaceDependencies dependencies;
    dependencies.choose_directory = [left, right, alternate_left, call = std::make_shared<std::atomic_int>()]
        (bool left_tree, std::string&) mutable {
        if (!left_tree) return std::optional<std::filesystem::path>(right);
        const int selection = call->fetch_add(1, std::memory_order_relaxed);
        return std::optional<std::filesystem::path>(selection == 0 ? left : alternate_left);
    };
    dependencies.analyze = [&](const std::filesystem::path&, const std::filesystem::path&,
                               const FileFolderDiffOptions&, std::stop_token cancellation)
        -> OperationResult<FileFolderDiffReport> {
        analyzer_started.store(true, std::memory_order_release);
        if (block_for_cancel.load(std::memory_order_relaxed)) {
            while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
            // Deliberately model a dependency that returns a late complete-looking result after cancellation.
            return one_change_report();
        }
        return one_change_report();
    };

    Harness harness(std::move(dependencies));
    harness.choose_both();
    harness.start_comparison();
    REQUIRE(pump_until([&] { return analyzer_started.load(std::memory_order_acquire); }));
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel");
    REQUIRE(cancel != nullptr);
    cancel->do_callback();
    REQUIRE(harness.wait_for_idle());
    CHECK(harness.visible_text().find("No partial report is available") != std::string::npos);
    CHECK(harness.visible_text().find("relative-file.txt") == std::string::npos);

    block_for_cancel.store(false, std::memory_order_relaxed);
    harness.start_comparison();
    REQUIRE(harness.wait_for_idle());
    REQUIRE(harness.visible_text().find("relative-file.txt") != std::string::npos);

    std::vector<Fl_Button*> buttons;
    collect_widgets(*harness.page, buttons);
    Fl_Button* left_browse = nullptr;
    for (auto* button : buttons) {
        const char* label = button->label();
        if (label != nullptr && std::string_view(label).find("Browse") != std::string_view::npos) {
            left_browse = button;
            break;
        }
    }
    REQUIRE(left_browse != nullptr);
    left_browse->do_callback();
    CHECK(harness.visible_text().find("No current report") != std::string::npos);
    CHECK(harness.visible_text().find("relative-file.txt") == std::string::npos);
}

} // namespace
