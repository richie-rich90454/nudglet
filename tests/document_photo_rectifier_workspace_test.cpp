// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/document_photo_rectifier_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Value_Slider.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <stdexcept>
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

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = root / ("nudglet-document-rectifier-ui-" + std::to_string(nonce) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create document rectifier test directory", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique document rectifier test directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

struct Script final {
    // 0 succeeds, 1 waits for cancellation, and 2 returns a deterministic processing error.
    std::atomic<int> rectify_mode{};
    std::atomic<int> rectify_calls{};
    std::atomic<int> last_orientation{};
    std::atomic<int> last_top_sag_percent{};
    std::atomic<bool> source_picker_called{};
    std::atomic<bool> destination_picker_called{};
};

using Dependencies = nudglet::desktop::DocumentPhotoRectifierWorkspaceDependencies;
using namespace nudglet::diagnostics;

[[nodiscard]] DecodedRasterImage test_image() {
    DecodedRasterImage image;
    image.width = 4U;
    image.height = 4U;
    image.row_stride = 12U;
    image.rgb24.resize(image.row_stride * image.height);
    for (std::size_t pixel = 0U; pixel < image.rgb24.size(); pixel += 3U) {
        image.rgb24[pixel] = 225U;
        image.rgb24[pixel + 1U] = 220U;
        image.rgb24[pixel + 2U] = 210U;
    }
    return image;
}

[[nodiscard]] DocumentPhotoQuadrilateral test_corners() {
    DocumentPhotoQuadrilateral corners{};
    corners.corners = {DocumentPhotoPoint{0.0, 0.0}, DocumentPhotoPoint{3.0, 0.0},
                       DocumentPhotoPoint{3.0, 3.0}, DocumentPhotoPoint{0.0, 3.0}};
    return corners;
}

[[nodiscard]] DocumentPhotoCornerDetection test_detection() {
    return {test_corners(), 0.82, 0.76, true};
}

[[nodiscard]] DocumentPhotoRectifierResult test_result(
    const DocumentPhotoQuadrilateral& corners, const DocumentPhotoRectifierOptions& options) {
    DocumentPhotoRectifierResult result;
    result.preview.width = 4U;
    result.preview.height = 4U;
    result.preview.row_stride = 12U;
    result.preview.rgb24 = test_image().rgb24;
    result.metadata.source_width = 4U;
    result.metadata.source_height = 4U;
    result.metadata.preview_width = 4U;
    result.metadata.preview_height = 4U;
    result.metadata.selected_corners = corners;
    result.metadata.orientation = options.orientation;
    result.metadata.orientation_corrected = options.orientation != DocumentPhotoOrientation::upright;
    result.metadata.top_edge_sag_fraction = options.top_edge_sag_fraction;
    result.metadata.bottom_edge_sag_fraction = options.bottom_edge_sag_fraction;
    result.metadata.curvature_corrected = options.top_edge_sag_fraction > 0.0 ||
                                          options.bottom_edge_sag_fraction > 0.0;
    return result;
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

class RectifierHarness final {
public:
    RectifierHarness()
        : tabs(0, 0, 1200, 900), source_path(directory.path() / "source.png"),
          destination_path(directory.path() / "reviewed.png"), script(std::make_shared<Script>()) {
        {
            std::ofstream source(source_path, std::ios::binary);
            source.put('x');
            if (!source) throw std::runtime_error("could not create local image placeholder");
        }

        Dependencies dependencies;
        const auto selected_source = source_path;
        const auto selected_destination = destination_path;
        const auto injected_script = script;
        dependencies.choose_image = [injected_script, selected_source](std::string&) {
            injected_script->source_picker_called.store(true, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(selected_source);
        };
        dependencies.choose_destination = [injected_script, selected_destination](std::string&) {
            injected_script->destination_picker_called.store(true, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(selected_destination);
        };
        dependencies.decode_image = [](const std::filesystem::path&,
                                       const RasterImageDecodeOptions&,
                                       std::stop_token cancellation)
            -> nudglet::OperationResult<DecodedRasterImage> {
            if (cancellation.stop_requested()) {
                return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "scripted decode cancellation"};
            }
            return test_image();
        };
        dependencies.detect_corners = [](const DocumentPhotoRasterView&,
                                          const DocumentPhotoCornerDetectionOptions&,
                                          std::stop_token cancellation)
            -> nudglet::OperationResult<DocumentPhotoCornerDetection> {
            if (cancellation.stop_requested()) {
                return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "scripted detection cancellation"};
            }
            return test_detection();
        };
        dependencies.rectify = [injected_script](const DocumentPhotoRasterView&,
                                                  const DocumentPhotoQuadrilateral& corners,
                                                  const DocumentPhotoRectifierOptions& options,
                                                  std::stop_token cancellation)
            -> nudglet::OperationResult<DocumentPhotoRectifierResult> {
            injected_script->rectify_calls.fetch_add(1, std::memory_order_relaxed);
            injected_script->last_orientation.store(static_cast<int>(options.orientation), std::memory_order_relaxed);
            injected_script->last_top_sag_percent.store(
                static_cast<int>(options.top_edge_sag_fraction * 100.0 + 0.5), std::memory_order_relaxed);
            const int mode = injected_script->rectify_mode.load(std::memory_order_relaxed);
            if (mode == 1) {
                while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, "scripted rectification cancellation"};
            }
            if (mode == 2) {
                return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input, "scripted rectification failure"};
            }
            return test_result(corners, options);
        };
        workspace = std::make_unique<nudglet::desktop::DocumentPhotoRectifierWorkspace>(tabs, std::move(dependencies));
        REQUIRE(tabs.children() == 1);
        page = dynamic_cast<Fl_Group*>(tabs.child(0));
        REQUIRE(page != nullptr);
    }

    void load_and_suggest_corners() {
        auto* choose = find_widget<Fl_Button>(*page, "Choose document photo");
        auto* detect = find_widget<Fl_Button>(*page, "Suggest corners");
        auto* rectify = find_widget<Fl_Button>(*page, "Rectify & preview");
        REQUIRE(choose != nullptr);
        REQUIRE(detect != nullptr);
        REQUIRE(rectify != nullptr);
        choose->do_callback();
        REQUIRE(pump_until([&] { return detect->active(); }));
        CHECK(script->source_picker_called.load(std::memory_order_relaxed));
        detect->do_callback();
        REQUIRE(pump_until([&] { return rectify->active(); }));
    }

    void make_preview() {
        auto* rectify = find_widget<Fl_Button>(*page, "Rectify & preview");
        auto* review = find_widget<Fl_Check_Button>(*page, "I reviewed the before and after images");
        REQUIRE(rectify != nullptr);
        REQUIRE(review != nullptr);
        REQUIRE(rectify->active());
        rectify->do_callback();
        REQUIRE(pump_until([&] { return review->active(); }));
    }

    TemporaryDirectory directory;
    Fl_Tabs tabs;
    std::filesystem::path source_path;
    std::filesystem::path destination_path;
    std::shared_ptr<Script> script;
    std::unique_ptr<nudglet::desktop::DocumentPhotoRectifierWorkspace> workspace;
    Fl_Group* page{};
};

} // namespace

TEST_CASE("Document Photo Rectifier requires visible preview review and invalidates stale output on option changes") {
    RectifierHarness harness;
    harness.load_and_suggest_corners();

    auto* review = find_widget<Fl_Check_Button>(*harness.page, "I reviewed the before and after images");
    auto* export_button = find_widget<Fl_Button>(*harness.page, "Export reviewed copy");
    auto* orientation = find_widget<Fl_Choice>(*harness.page);
    auto* top_sag = find_widget<Fl_Value_Slider>(*harness.page);
    REQUIRE(review != nullptr);
    REQUIRE(export_button != nullptr);
    REQUIRE(orientation != nullptr);
    REQUIRE(top_sag != nullptr);

    CHECK_FALSE(export_button->active());
    export_button->do_callback();
    CHECK_FALSE(harness.script->destination_picker_called.load(std::memory_order_relaxed));
    harness.make_preview();
    CHECK(review->active());
    CHECK_FALSE(export_button->active());
    export_button->do_callback();
    CHECK_FALSE(harness.script->destination_picker_called.load(std::memory_order_relaxed));

    review->value(1);
    review->do_callback();
    CHECK(export_button->active());

    orientation->value(1);
    orientation->do_callback();
    CHECK_FALSE(review->active());
    CHECK_FALSE(export_button->active());
    CHECK(review->value() == 0);
    export_button->do_callback();
    CHECK_FALSE(harness.script->destination_picker_called.load(std::memory_order_relaxed));

    harness.make_preview();
    CHECK(harness.script->last_orientation.load(std::memory_order_relaxed) ==
          static_cast<int>(DocumentPhotoOrientation::clockwise_90));
    review->value(1);
    review->do_callback();
    CHECK(export_button->active());

    top_sag->value(0.06);
    top_sag->do_callback();
    CHECK_FALSE(review->active());
    CHECK_FALSE(export_button->active());
    CHECK(review->value() == 0);

    harness.make_preview();
    CHECK(harness.script->last_top_sag_percent.load(std::memory_order_relaxed) == 6);
    review->value(1);
    review->do_callback();
    REQUIRE(export_button->active());

    export_button->do_callback();
    CHECK(harness.script->destination_picker_called.load(std::memory_order_relaxed));
    REQUIRE(pump_until([&] { return std::filesystem::exists(harness.destination_path) && export_button->active(); }));
    CHECK(std::filesystem::file_size(harness.destination_path) > 0U);
}

TEST_CASE("Document Photo Rectifier keeps export closed after cancellation and processing errors") {
    RectifierHarness harness;
    harness.load_and_suggest_corners();

    auto* rectify = find_widget<Fl_Button>(*harness.page, "Rectify & preview");
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel");
    auto* review = find_widget<Fl_Check_Button>(*harness.page, "I reviewed the before and after images");
    auto* export_button = find_widget<Fl_Button>(*harness.page, "Export reviewed copy");
    REQUIRE(rectify != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(review != nullptr);
    REQUIRE(export_button != nullptr);

    harness.script->rectify_mode.store(1, std::memory_order_relaxed);
    const int cancelled_call = harness.script->rectify_calls.load(std::memory_order_relaxed) + 1;
    rectify->do_callback();
    REQUIRE(pump_until([&] { return harness.script->rectify_calls.load(std::memory_order_relaxed) >= cancelled_call; }));
    REQUIRE(cancel->active());
    cancel->do_callback();
    REQUIRE(pump_until([&] { return rectify->active() && !cancel->active(); }));
    CHECK_FALSE(review->active());
    CHECK_FALSE(export_button->active());

    harness.script->rectify_mode.store(2, std::memory_order_relaxed);
    const int failed_call = harness.script->rectify_calls.load(std::memory_order_relaxed) + 1;
    rectify->do_callback();
    REQUIRE(pump_until([&] {
        return harness.script->rectify_calls.load(std::memory_order_relaxed) >= failed_call && !cancel->active();
    }));
    CHECK_FALSE(review->active());
    CHECK_FALSE(export_button->active());
}

