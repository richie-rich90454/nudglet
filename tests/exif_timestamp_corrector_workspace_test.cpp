// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/exif_timestamp_corrector_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <future>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace {

[[nodiscard]] std::string_view label_of(const Fl_Widget& widget) {
    return widget.label() == nullptr ? std::string_view{} : std::string_view(widget.label());
}

template <typename Widget>
Widget* find_labeled_widget(Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child) == expected) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_labeled_widget<Widget>(*nested, expected); match != nullptr) return match;
        }
    }
    return nullptr;
}

[[nodiscard]] bool contains_label_fragment(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child == nullptr) continue;
        if (label_of(*child).find(expected) != std::string_view::npos) return true;
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child); nested != nullptr &&
            contains_label_fragment(*nested, expected)) return true;
    }
    return false;
}

void collect_settings_inputs(Fl_Group& group, std::vector<Fl_Input*>& inputs) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* input = dynamic_cast<Fl_Input*>(child); input != nullptr &&
            dynamic_cast<Fl_Multiline_Input*>(input) == nullptr &&
            dynamic_cast<Fl_Output*>(input) == nullptr) {
            inputs.push_back(input);
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr)
            collect_settings_inputs(*nested, inputs);
    }
}

[[nodiscard]] std::string_view value_of(const Fl_Input& input) {
    return input.value() == nullptr ? std::string_view{} : std::string_view(input.value());
}

template <typename Widget>
Widget* find_widget_at_y(Fl_Group& group, int y) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (child->y() == y) {
            if (auto* match = dynamic_cast<Widget*>(child); match != nullptr) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget_at_y<Widget>(*nested, y); match != nullptr) return match;
        }
    }
    return nullptr;
}

Fl_Hold_Browser* find_browser_with_row(Fl_Group& group, std::string_view fragment) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child == nullptr) continue;
        if (auto* browser = dynamic_cast<Fl_Hold_Browser*>(child); browser != nullptr) {
            for (int row = 1; row <= browser->size(); ++row) {
                const char* text = browser->text(row);
                if (text != nullptr && std::string_view(text).find(fragment) != std::string_view::npos)
                    return browser;
            }
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_browser_with_row(*nested, fragment); match != nullptr) return match;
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
            path_ = root / ("nudglet-exif-workspace-" + std::to_string(nonce) + "-" + std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists)
                throw std::filesystem::filesystem_error("create temporary test directory", path_, error);
        }
        throw std::runtime_error("could not reserve a unique EXIF workspace test directory");
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] std::vector<std::byte> make_tiff_fixture() {
    std::vector<std::byte> bytes(46U, std::byte{0});
    const auto put16 = [&bytes](std::size_t offset, std::uint16_t value) {
        bytes[offset] = static_cast<std::byte>(value & 0xFFU);
        bytes[offset + 1U] = static_cast<std::byte>(value >> 8U);
    };
    const auto put32 = [&bytes](std::size_t offset, std::uint32_t value) {
        for (std::size_t index = 0U; index < 4U; ++index)
            bytes[offset + index] = static_cast<std::byte>((value >> (index * 8U)) & 0xFFU);
    };
    bytes[0U] = static_cast<std::byte>('I');
    bytes[1U] = static_cast<std::byte>('I');
    put16(2U, 42U);
    put32(4U, 8U);
    put16(8U, 1U);
    put16(10U, 0x0132U); // DateTime
    put16(12U, 2U);      // ASCII
    put32(14U, 20U);
    put32(18U, 26U);
    put32(22U, 0U);
    constexpr std::string_view timestamp{"2024:01:01 00:00:00"};
    for (std::size_t index = 0U; index < timestamp.size(); ++index)
        bytes[26U + index] = static_cast<std::byte>(timestamp[index]);
    return bytes;
}

void write_bytes(const std::filesystem::path& path, const std::vector<std::byte>& bytes) {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    output.write(reinterpret_cast<const char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!output) throw std::runtime_error("could not write EXIF workspace test image");
}

[[nodiscard]] std::vector<std::byte> read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not read EXIF workspace test image");
    input.seekg(0, std::ios::end);
    const auto length = input.tellg();
    if (length < 0) throw std::runtime_error("could not size EXIF workspace test image");
    input.seekg(0, std::ios::beg);
    std::vector<std::byte> bytes(static_cast<std::size_t>(length));
    input.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!input) throw std::runtime_error("could not read complete EXIF workspace test image");
    return bytes;
}

[[nodiscard]] bool wait_for_status(Fl_Group& page, std::string_view fragment,
                                   std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    auto* status = find_widget_at_y<Fl_Box>(page, page.y() + 307);
    if (status == nullptr) return false;
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (label_of(*status).find(fragment) != std::string_view::npos) return true;
        Fl::wait(0.01);
    }
    return label_of(*status).find(fragment) != std::string_view::npos;
}

void configure_simple_correction(Fl_Group& page) {
    std::vector<Fl_Input*> inputs;
    collect_settings_inputs(page, inputs);
    std::sort(inputs.begin(), inputs.end(), [](const Fl_Input* left, const Fl_Input* right) {
        return std::pair{left->y(), left->x()} < std::pair{right->y(), right->x()};
    });
    REQUIRE(inputs.size() == 8U);
    inputs[0]->value("0");
    inputs[0]->do_callback();
    inputs[5]->value("60");
    inputs[5]->do_callback();
}

[[nodiscard]] nudglet::desktop::ExifTimestampCorrectorWorkspaceCallbacks
make_callbacks(std::vector<std::filesystem::path> images, std::filesystem::path output_directory) {
    nudglet::desktop::ExifTimestampCorrectorWorkspaceCallbacks callbacks;
    callbacks.choose_images = [images = std::move(images)]() mutable {
        return std::optional<std::vector<std::filesystem::path>>{images};
    };
    callbacks.choose_output_directory = [directory = std::move(output_directory)]() mutable {
        return std::optional<std::filesystem::path>{directory};
    };
    return callbacks;
}

} // namespace

TEST_CASE("EXIF corrector exposes explicit timezone, DST, drift, and date controls") {
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::ExifTimestampCorrectorWorkspace workspace(parent_tabs);

    REQUIRE(parent_tabs.children() == 1);
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    CHECK(label_of(*page) == "EXIF Timestamp & Timezone Corrector");
    CHECK(contains_label_fragment(*page, "all DST adjustments are manual"));
    CHECK(contains_label_fragment(*page, "no regional rules are inferred"));
    CHECK(contains_label_fragment(*page, "Originals stay read-only"));

    std::vector<Fl_Input*> inputs;
    collect_settings_inputs(*page, inputs);
    REQUIRE(inputs.size() == 8);
    std::sort(inputs.begin(), inputs.end(), [](const Fl_Input* left, const Fl_Input* right) {
        return std::pair{left->y(), left->x()} < std::pair{right->y(), right->x()};
    });

    // The four fields on each row are ordered as labeled in the workspace: source/target
    // offsets and DST adjustments, then drift/correction/date values and one disabled field.
    const std::array<std::string_view, 8> requested_values{
        "-300", "330", "60", "30", "45", "-90", "2", ""};
    for (std::size_t index = 0; index < requested_values.size() - 1U; ++index) {
        inputs[index]->value(std::string(requested_values[index]).c_str());
        inputs[index]->do_callback();
        CHECK(value_of(*inputs[index]) == requested_values[index]);
    }
    CHECK_FALSE(inputs.back()->active());

    auto* choose_images = find_labeled_widget<Fl_Button>(*page, "Choose images and queue...");
    auto* choose_output = find_labeled_widget<Fl_Button>(*page, "Choose output folder...");
    auto* preview = find_labeled_widget<Fl_Button>(*page, "Preview corrections");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* write_batch = find_labeled_widget<Fl_Button>(*page, "Write corrected batch");
    auto* undo_selected = find_labeled_widget<Fl_Button>(*page, "Undo selected to new copy");
    REQUIRE(choose_images != nullptr);
    REQUIRE(choose_output != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(write_batch != nullptr);
    REQUIRE(undo_selected != nullptr);
    CHECK(choose_images->active());
    CHECK(choose_output->active());
    CHECK(preview->active());
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(write_batch->active());
    CHECK_FALSE(undo_selected->active());
    CHECK(contains_label_fragment(*page, "Correction settings changed. Preview again before writing or undoing."));

    // Do not open native file or folder dialogs in this headless workflow test. With no
    // queued input and no selected output directory, preview must stop before any file I/O.
    preview->do_callback();
    auto* status = find_labeled_widget<Fl_Box>(*page,
        "Queue at least one supported local image before previewing.");
    REQUIRE(status != nullptr);
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(write_batch->active());
    CHECK_FALSE(undo_selected->active());
    CHECK(contains_label_fragment(*page, "No images have been read"));
    CHECK(contains_label_fragment(*page, "Per-image results and reversible EXIF change records"));
}

TEST_CASE("EXIF corrector previews each queued image and preflights an atomic no-overwrite batch") {
    TemporaryDirectory temporary;
    const auto input_directory = temporary.path() / "inputs";
    const auto output_directory = temporary.path() / "outputs";
    REQUIRE(std::filesystem::create_directory(input_directory));
    REQUIRE(std::filesystem::create_directory(output_directory));
    const auto source_bytes = make_tiff_fixture();
    const auto first_source = input_directory / "first.tif";
    const auto second_source = input_directory / "second.tif";
    write_bytes(first_source, source_bytes);
    write_bytes(second_source, source_bytes);

    auto callbacks = make_callbacks({first_source, second_source}, output_directory);
    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::ExifTimestampCorrectorWorkspace workspace(parent_tabs, std::move(callbacks));
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    auto* choose_images = find_labeled_widget<Fl_Button>(*page, "Choose images and queue...");
    auto* choose_output = find_labeled_widget<Fl_Button>(*page, "Choose output folder...");
    auto* preview = find_labeled_widget<Fl_Button>(*page, "Preview corrections");
    auto* write_batch = find_labeled_widget<Fl_Button>(*page, "Write corrected batch");
    REQUIRE(choose_images != nullptr);
    REQUIRE(choose_output != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(write_batch != nullptr);

    choose_images->do_callback();
    choose_output->do_callback();
    configure_simple_correction(*page);
    preview->do_callback();
    REQUIRE(wait_for_status(*page, "Preview completed: 2 corrected"));

    auto* results = find_browser_with_row(*page, "tiff");
    REQUIRE(results != nullptr);
    REQUIRE(results->size() == 2);
    CHECK(std::string_view(results->text(1)).find("corrected") != std::string_view::npos);
    results->value(2);
    results->do_callback();
    auto* summary = find_widget_at_y<Fl_Multiline_Output>(*page, page->y() + 332);
    REQUIRE(summary != nullptr);
    CHECK(std::string_view(summary->value()).find("Image 02") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("Source SHA-256:") != std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("second.tif") == std::string_view::npos);
    auto* changes = find_browser_with_row(*page, "DateTime:");
    REQUIRE(changes != nullptr);
    CHECK(changes->size() == 1);
    changes->value(1);
    changes->do_callback();
    bool found_change_detail = false;
    for (int index = 0; index < page->children(); ++index) {
        auto* child = page->child(index);
        auto* output = dynamic_cast<Fl_Multiline_Output*>(child);
        if (output != nullptr && output != summary && output->value() != nullptr &&
            std::string_view(output->value()).find("Before: 2024:01:01 00:00:00") != std::string_view::npos &&
            std::string_view(output->value()).find("After: 2024:01:01 00:01:00") != std::string_view::npos)
            found_change_detail = true;
    }
    if (!found_change_detail) {
        for (int index = 0; index < page->children(); ++index) {
            auto* nested = dynamic_cast<Fl_Group*>(page->child(index));
            if (nested == nullptr) continue;
            for (int child_index = 0; child_index < nested->children(); ++child_index) {
                auto* output = dynamic_cast<Fl_Multiline_Output*>(nested->child(child_index));
                if (output != nullptr && output != summary && output->value() != nullptr &&
                    std::string_view(output->value()).find("Before: 2024:01:01 00:00:00") != std::string_view::npos &&
                    std::string_view(output->value()).find("After: 2024:01:01 00:01:00") != std::string_view::npos)
                    found_change_detail = true;
            }
        }
    }
    CHECK(found_change_detail);
    CHECK(write_batch->active());
    CHECK(read_bytes(first_source) == source_bytes);
    CHECK(read_bytes(second_source) == source_bytes);

    const auto collision = output_directory / "corrected-002.tiff";
    const std::vector<std::byte> sentinel{std::byte{0xCA}, std::byte{0xFE}, std::byte{0x01}};
    write_bytes(collision, sentinel);
    write_batch->do_callback();
    CHECK(std::filesystem::exists(collision));
    CHECK_FALSE(std::filesystem::exists(output_directory / "corrected-001.tiff"));
    CHECK(read_bytes(collision) == sentinel);

    std::filesystem::remove(collision);
    write_batch->do_callback();
    const auto first_output = output_directory / "corrected-001.tiff";
    const auto second_output = output_directory / "corrected-002.tiff";
    REQUIRE(std::filesystem::exists(first_output));
    REQUIRE(std::filesystem::exists(second_output));
    CHECK(read_bytes(first_output) != source_bytes);
    CHECK(read_bytes(second_output) != source_bytes);
    CHECK(read_bytes(first_source) == source_bytes);
    CHECK(read_bytes(second_source) == source_bytes);
    CHECK(wait_for_status(*page, "Created and read-back verified 2 new corrected image copy/copies"));
}

TEST_CASE("EXIF corrector supports active preview cancellation without a native chooser") {
    TemporaryDirectory temporary;
    const auto input_directory = temporary.path() / "inputs";
    const auto output_directory = temporary.path() / "outputs";
    REQUIRE(std::filesystem::create_directory(input_directory));
    REQUIRE(std::filesystem::create_directory(output_directory));
    const auto source = input_directory / "cancel.tif";
    const auto source_bytes = make_tiff_fixture();
    write_bytes(source, source_bytes);

    std::mutex gate_mutex;
    std::condition_variable gate_changed;
    std::promise<void> worker_entered;
    auto entered = worker_entered.get_future();
    auto callbacks = make_callbacks({source}, output_directory);
    callbacks.before_preview_work = [&gate_mutex, &gate_changed, &worker_entered](std::stop_token stop) {
        worker_entered.set_value();
        std::stop_callback wake_on_cancel(stop, [&gate_changed] { gate_changed.notify_all(); });
        std::unique_lock lock(gate_mutex);
        gate_changed.wait(lock, [stop] { return stop.stop_requested(); });
    };

    Fl_Tabs parent_tabs(0, 0, 1400, 900);
    nudglet::desktop::ExifTimestampCorrectorWorkspace workspace(parent_tabs, std::move(callbacks));
    auto* page = dynamic_cast<Fl_Group*>(parent_tabs.child(0));
    REQUIRE(page != nullptr);
    auto* choose_images = find_labeled_widget<Fl_Button>(*page, "Choose images and queue...");
    auto* preview = find_labeled_widget<Fl_Button>(*page, "Preview corrections");
    auto* cancel = find_labeled_widget<Fl_Button>(*page, "Cancel");
    auto* write_batch = find_labeled_widget<Fl_Button>(*page, "Write corrected batch");
    REQUIRE(choose_images != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(write_batch != nullptr);
    choose_images->do_callback();
    configure_simple_correction(*page);
    preview->do_callback();

    REQUIRE(entered.wait_for(std::chrono::seconds(2)) == std::future_status::ready);
    CHECK(cancel->active());
    CHECK_FALSE(preview->active());
    cancel->do_callback();
    REQUIRE(wait_for_status(*page, "Preview completed: 0 corrected, 0 unchanged, 0 failed, 1 cancelled"));
    CHECK_FALSE(cancel->active());
    CHECK_FALSE(write_batch->active());
    CHECK(read_bytes(source) == source_bytes);
    CHECK_FALSE(std::filesystem::exists(output_directory / "corrected-001.tiff"));
    auto* results = find_browser_with_row(*page, "cancelled");
    REQUIRE(results != nullptr);
    CHECK(results->size() == 1);
}

