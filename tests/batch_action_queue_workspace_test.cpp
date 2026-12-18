// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/batch_action_queue_workspace.h"

#include "app/cli/batch_action_queue_adapters.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Progress.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace {

namespace batch = nudglet::batch_action_queue;
using nudglet::desktop::BatchActionQueueWorkspace;

class TemporaryDirectory final {
  public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-batch-workspace-" + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1U)));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    TemporaryDirectory(const TemporaryDirectory&) = delete;
    TemporaryDirectory& operator=(const TemporaryDirectory&) = delete;

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

struct QueueFixture {
    explicit QueueFixture(BatchActionQueueWorkspace::OperationActivity activity = {})
        : tabs(0, 0, 1200, 900), workspace(tabs, std::move(activity)) {}

    Fl_Tabs tabs;
    BatchActionQueueWorkspace workspace;
};

[[nodiscard]] Fl_Group& workspace_page(Fl_Tabs& tabs) {
    REQUIRE(tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(tabs.child(0));
    REQUIRE(page != nullptr);
    return *page;
}

template <typename Widget>
Widget* find_widget(Fl_Group& group, std::string_view exact_label = {}) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) {
            const char* label = child->label();
            if (exact_label.empty() || (label != nullptr && exact_label == label)) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget<Widget>(*nested, exact_label); match != nullptr) return match;
        }
    }
    return nullptr;
}

[[nodiscard]] Fl_Button& button(Fl_Group& page, std::string_view label) {
    auto* found = find_widget<Fl_Button>(page, label);
    REQUIRE(found != nullptr);
    return *found;
}

[[nodiscard]] Fl_Box* find_box(Fl_Group& group, std::string_view label_fragment) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* box = dynamic_cast<Fl_Box*>(child);
            box != nullptr && box->label() != nullptr &&
            std::string_view(box->label()).find(label_fragment) != std::string_view::npos) {
            return box;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* box = find_box(*nested, label_fragment); box != nullptr) return box;
        }
    }
    return nullptr;
}

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

} // namespace

TEST_CASE("Batch Action Queue workspace builds an empty queue with conservative gating") {
    std::size_t activity_calls = 0U;
    {
        QueueFixture fixture([&](bool) {
            ++activity_calls;
            return true;
        });
        auto& page = workspace_page(fixture.tabs);
        CHECK(label_of(page) == "Batch Action Queue");

        auto* actions = find_widget<Fl_Choice>(page);
        REQUIRE(actions != nullptr);
        // Fl_Menu_::size() includes the terminating null item in FLTK 1.4.5.
        REQUIRE(actions->size() ==
                static_cast<int>(batch::kRegisteredActions.size()) + 1);
        CHECK(actions->value() == 0);
        CHECK(std::string_view(actions->text(0)) == batch::kRegisteredActions.front().label);

        CHECK(button(page, "Add selected files").active());
        CHECK(button(page, "Choose files…").active());
        CHECK_FALSE(button(page, "Remove selected").active());
        CHECK_FALSE(button(page, "Clear queue").active());
        CHECK_FALSE(button(page, "Run queued actions").active());
        CHECK_FALSE(button(page, "Cancel queue").active());
        CHECK(button(page, "Load saved queue…").active());
        CHECK(find_widget<Fl_Progress>(page) != nullptr);

        // The injected activity slot is only reserved by an actual run.
        CHECK(activity_calls == 0U);
    }
    CHECK(activity_calls == 0U);
}

TEST_CASE("Batch Action Queue workspace follows the registered action catalog") {
    QueueFixture fixture;
    auto& page = workspace_page(fixture.tabs);
    auto* actions = find_widget<Fl_Choice>(page);
    auto* profile = find_widget<Fl_Input>(page, "Profile");
    auto* profile_button = find_widget<Fl_Button>(page, "Choose profile");
    REQUIRE(actions != nullptr);
    REQUIRE(profile != nullptr);
    REQUIRE(profile_button != nullptr);

    CHECK_FALSE(profile->active());
    CHECK_FALSE(profile_button->active());

    actions->value(3); // PDF Submission Preflight
    actions->do_callback();
    CHECK(profile->active());
    CHECK(profile_button->active());

    actions->value(0);
    actions->do_callback();
    CHECK_FALSE(profile->active());
    CHECK_FALSE(profile_button->active());

    const auto status = [&] {
        auto* box = find_box(page, "This action accepts no extra options.");
        return box != nullptr;
    };
    CHECK(status());

    actions->value(4);
    actions->do_callback();
    CHECK(find_box(page, "Declared MIME is optional for File Identity.") != nullptr);

    actions->value(5);
    actions->do_callback();
    CHECK(find_box(page, "Confirm the channel order.") != nullptr);

    actions->value(6);
    actions->do_callback();
    CHECK(find_box(page, "Choose MP4 or WebM as the compatibility target.") != nullptr);
}

TEST_CASE("Batch Action Queue workspace refuses an empty run without writing or reserving activity") {
    TemporaryDirectory directory;
    std::size_t activity_calls = 0U;
    QueueFixture fixture([&](bool) {
        ++activity_calls;
        return true;
    });
    auto& page = workspace_page(fixture.tabs);

    auto* output_directory = find_widget<Fl_Input>(page, "Existing output folder");
    auto* output_manifest = find_widget<Fl_Input>(page, "New result manifest");
    auto* detail = find_box(page, "Select an existing result folder and a new manifest path.");
    REQUIRE(output_directory != nullptr);
    REQUIRE(output_manifest != nullptr);
    REQUIRE(detail != nullptr);

    const auto manifest_path = directory.path() / "result.json";
    const auto directory_text = directory.path().string();
    const auto manifest_text = manifest_path.string();
    output_directory->value(directory_text.c_str());
    output_manifest->value(manifest_text.c_str());

    button(page, "Run queued actions").do_callback();

    CHECK_FALSE(std::filesystem::exists(manifest_path));
    CHECK(activity_calls == 0U);
    CHECK(label_of(*detail) ==
          "Queue is empty or the bounded request manifest could not be serialized.");
    CHECK_FALSE(button(page, "Cancel queue").active());
}

TEST_CASE("Batch Action Queue workspace no-ops on removal, clearing, and cancellation while idle") {
    QueueFixture fixture;
    auto& page = workspace_page(fixture.tabs);

    button(page, "Remove selected").do_callback();
    button(page, "Clear queue").do_callback();

    // Clearing an already empty queue reports the in-memory state and stays gated.
    auto* status = find_box(page, "The in-memory queue is empty.");
    REQUIRE(status != nullptr);
    CHECK_FALSE(button(page, "Run queued actions").active());

    button(page, "Cancel queue").do_callback();
    CHECK(label_of(*status) == "The in-memory queue is empty.");
    CHECK(label_of(*status).find("Cancellation requested.") == std::string_view::npos);
}
