// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/binary_hex_inspector_workspace.h"
#include "app/desktop/binary_region_export.h"

#include <FL/Fl.H>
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
#include <filesystem>
#include <fstream>
#include <iterator>
#include <stop_token>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <variant>

namespace {

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        static std::atomic<unsigned long long> sequence{};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() /
                ("nudglet-binary-region-" + std::to_string(nonce) + "-" +
                 std::to_string(sequence.fetch_add(1U, std::memory_order_relaxed)));
        std::filesystem::create_directory(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

private:
    std::filesystem::path path_;
};

[[nodiscard]] bool contains_label(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child->label() != nullptr && std::string_view(child->label()).find(expected) != std::string_view::npos) {
            return true;
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && contains_label(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] Fl_Button* find_button(Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (auto* button = dynamic_cast<Fl_Button*>(child);
            button != nullptr && button->label() != nullptr && expected == button->label()) {
            return button;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* found = find_button(*nested, expected); found != nullptr) return found;
        }
    }
    return nullptr;
}

[[nodiscard]] Fl_Button* find_button_impl(Fl_Group& group, std::string_view expected,
                                          std::size_t requested_index, std::size_t& index_found) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (auto* button = dynamic_cast<Fl_Button*>(child);
            button != nullptr && button->label() != nullptr && expected == button->label()) {
            if (index_found == requested_index) return button;
            ++index_found;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* button = find_button_impl(*nested, expected, requested_index, index_found);
                button != nullptr) {
                return button;
            }
        }
    }
    return nullptr;
}

[[nodiscard]] Fl_Button* find_button(Fl_Group& group, std::string_view expected,
                                     std::size_t requested_index) {
    std::size_t index_found{};
    return find_button_impl(group, expected, requested_index, index_found);
}

template <typename Widget>
[[nodiscard]] Widget* find_labeled_widget(Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (auto* matching = dynamic_cast<Widget*>(child);
            matching != nullptr && matching->label() != nullptr && expected == matching->label()) {
            return matching;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* matching = find_labeled_widget<Widget>(*nested, expected); matching != nullptr) {
                return matching;
            }
        }
    }
    return nullptr;
}

[[nodiscard]] Fl_Int_Input* find_integer_input_impl(Fl_Group& group, std::size_t requested_index,
                                                    std::size_t& index_found) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (auto* input = dynamic_cast<Fl_Int_Input*>(child); input != nullptr) {
            if (index_found == requested_index) return input;
            ++index_found;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* input = find_integer_input_impl(*nested, requested_index, index_found); input != nullptr)
                return input;
        }
    }
    return nullptr;
}

[[nodiscard]] Fl_Int_Input* find_integer_input(Fl_Group& group, std::size_t requested_index) {
    std::size_t index_found{};
    return find_integer_input_impl(group, requested_index, index_found);
}

template <typename Predicate>
[[nodiscard]] bool pump_until(Predicate predicate,
                              std::chrono::milliseconds timeout = std::chrono::seconds(5)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        if (predicate()) return true;
        Fl::wait(0.01);
    }
    return predicate();
}

[[nodiscard]] std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

TEST_CASE("Binary region export creates a new file and verifies the exact selected bytes") {
    TemporaryDirectory directory;
    const auto source = directory.path() / "source.bin";
    const auto destination = directory.path() / "region.bin";
    const std::string source_bytes{"A\0B\xff" "C\x7f", 6U};
    {
        std::ofstream output(source, std::ios::binary);
        output.write(source_bytes.data(), static_cast<std::streamsize>(source_bytes.size()));
    }
    const std::string region{"\0B\xff", 3U};

    const auto result = nudglet::desktop::save_binary_region_new_file(source, destination, region);
    REQUIRE(std::holds_alternative<nudglet::desktop::BinaryRegionSaveReport>(result));
    const auto& report = std::get<nudglet::desktop::BinaryRegionSaveReport>(result);
    CHECK(report.bytes_written == region.size());
    CHECK(report.exact_readback_verified);
    CHECK(read_bytes(destination) == region);
    CHECK(read_bytes(source) == source_bytes);
}

TEST_CASE("Binary region export preserves an existing destination and refuses source replacement") {
    TemporaryDirectory directory;
    const auto source = directory.path() / "source.bin";
    const auto existing = directory.path() / "existing.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "source";
    }
    {
        std::ofstream output(existing, std::ios::binary);
        output << "keep";
    }

    const auto existing_result = nudglet::desktop::save_binary_region_new_file(source, existing, "new");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(existing_result));
    CHECK(std::get<nudglet::OperationError>(existing_result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(read_bytes(existing) == "keep");

    const auto source_result = nudglet::desktop::save_binary_region_new_file(source, source, "changed");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(source_result));
    CHECK(std::get<nudglet::OperationError>(source_result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(read_bytes(source) == "source");
}

TEST_CASE("Binary region export honors cancellation and the 16 MiB region limit") {
    TemporaryDirectory directory;
    const auto source = directory.path() / "source.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "source";
    }

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = nudglet::desktop::save_binary_region_new_file(
        source, directory.path() / "cancelled.bin", "bytes", cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
    CHECK_FALSE(std::filesystem::exists(directory.path() / "cancelled.bin"));

    std::string oversized(nudglet::diagnostics::kBinaryHexInspectorMaximumRegionBytes + 1U, 'x');
    const auto too_large = nudglet::desktop::save_binary_region_new_file(
        source, directory.path() / "oversized.bin", oversized);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_large));
    CHECK(std::get<nudglet::OperationError>(too_large).code == nudglet::OperationErrorCode::invalid_input);
    CHECK_FALSE(std::filesystem::exists(directory.path() / "oversized.bin"));
}

TEST_CASE("Binary inspector workspace exposes a separate verified region save action") {
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs);

    CHECK(contains_label(parent_tabs, "Save region…"));
    CHECK(contains_label(parent_tabs,
                         "Existing destinations are never replaced; saved bytes are read back and verified."));
    const auto* save_button = find_button(parent_tabs, "Save region…");
    REQUIRE(save_button != nullptr);
    CHECK_FALSE(save_button->active());
}

TEST_CASE("Binary inspector workspace inspects selected input without exposing its parent path or bytes in the report") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "private" / "fixture.bin";
    std::atomic<bool> read_completed{};
    std::atomic<bool> read_limit_was_bounded{};
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [selected](bool choose_primary) -> std::optional<std::filesystem::path> {
        return choose_primary ? std::optional<std::filesystem::path>(selected) : std::nullopt;
    };
    services.read_file = [&](const std::filesystem::path&, std::size_t maximum_bytes,
                             std::stop_token cancellation, std::string&) -> std::optional<std::string> {
        read_limit_was_bounded.store(maximum_bytes == (64U << 20U), std::memory_order_relaxed);
        read_completed.store(true, std::memory_order_release);
        return std::string("PRIVATE-BINARY-CONTENT");
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose = find_button(parent_tabs, "Choose file…");
    auto* inspect = find_button(parent_tabs, "Inspect");
    auto* save = find_button(parent_tabs, "Save region…");
    REQUIRE(summary != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(save != nullptr);

    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] {
        return read_completed.load(std::memory_order_acquire) &&
               std::string_view(summary->value()).find("fixture.bin") != std::string_view::npos;
    }));

    const std::string report(summary->value());
    CHECK(report.find("fixture.bin") != std::string::npos);
    CHECK(report.find(directory.path().string()) == std::string::npos);
    CHECK(report.find("PRIVATE-BINARY-CONTENT") == std::string::npos);
    CHECK(read_limit_was_bounded.load(std::memory_order_relaxed));
}

TEST_CASE("Binary inspector workspace compares selected files and reports byte differences") {
    TemporaryDirectory directory;
    const auto first = directory.path() / "first.bin";
    const auto second = directory.path() / "second.bin";
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [first, second](bool choose_primary) -> std::optional<std::filesystem::path> {
        return choose_primary ? first : second;
    };
    services.read_file = [first](const std::filesystem::path& path, std::size_t,
                                 std::stop_token, std::string&) -> std::optional<std::string> {
        return path == first ? std::string("ABC") : std::string("AXC");
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose_primary = find_button(parent_tabs, "Choose file…", 0U);
    auto* choose_secondary = find_button(parent_tabs, "Choose file…", 1U);
    auto* compare = find_button(parent_tabs, "Compare");
    REQUIRE(summary != nullptr);
    REQUIRE(choose_primary != nullptr);
    REQUIRE(choose_secondary != nullptr);
    REQUIRE(compare != nullptr);

    choose_primary->do_callback();
    choose_secondary->do_callback();
    compare->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("First file: first.bin") != std::string_view::npos &&
               std::string_view(summary->value()).find("differences: 1") != std::string_view::npos;
    }));
    CHECK(std::string_view(summary->value()).find(directory.path().string()) == std::string_view::npos);
}

TEST_CASE("Binary inspector workspace reports injected read failures without creating output") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "failure.bin";
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [selected](bool) -> std::optional<std::filesystem::path> { return selected; };
    services.read_file = [](const std::filesystem::path&, std::size_t, std::stop_token,
                            std::string& error_text) -> std::optional<std::string> {
        error_text = "The selected file could not be read completely.";
        return std::nullopt;
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose = find_button(parent_tabs, "Choose file…");
    auto* inspect = find_button(parent_tabs, "Inspect");
    auto* save = find_button(parent_tabs, "Save region…");
    REQUIRE(summary != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(save != nullptr);
    choose->do_callback();
    inspect->do_callback();

    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("could not be read completely") !=
               std::string_view::npos;
    }));
    CHECK(std::string_view(summary->value()).find(directory.path().string()) == std::string_view::npos);
    CHECK_FALSE(save->active());
}

TEST_CASE("Binary inspector workspace cancellation stops a pending local read") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "slow.bin";
    std::atomic<bool> read_started{};
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [selected](bool) -> std::optional<std::filesystem::path> { return selected; };
    services.read_file = [&](const std::filesystem::path&, std::size_t, std::stop_token cancellation,
                             std::string& error_text) -> std::optional<std::string> {
        read_started.store(true, std::memory_order_release);
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        error_text = "File reading was cancelled.";
        return std::nullopt;
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose = find_button(parent_tabs, "Choose file…");
    auto* inspect = find_button(parent_tabs, "Inspect");
    auto* cancel = find_button(parent_tabs, "Cancel");
    auto* save = find_button(parent_tabs, "Save region…");
    REQUIRE(summary != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(save != nullptr);
    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return read_started.load(std::memory_order_acquire); }));
    REQUIRE(pump_until([&] { return cancel->active(); }));
    cancel->do_callback();

    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("cancelled") != std::string_view::npos;
    }));
    CHECK_FALSE(save->active());
}

TEST_CASE("Binary inspector workspace previews and saves only reviewed bytes to a new verified file") {
    TemporaryDirectory directory;
    const auto source = directory.path() / "source.bin";
    const auto destination = directory.path() / "reviewed-region.bin";
    std::string source_bytes(256U, '\0');
    for (std::size_t index = 0U; index < source_bytes.size(); ++index) {
        source_bytes[index] = static_cast<char>((index * 37U) & 0xFFU);
    }
    {
        std::ofstream output(source, std::ios::binary);
        output.write(source_bytes.data(), static_cast<std::streamsize>(source_bytes.size()));
    }
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [source](bool) -> std::optional<std::filesystem::path> { return source; };
    services.choose_destination = [destination]() -> std::optional<std::filesystem::path> {
        return destination;
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose = find_button(parent_tabs, "Choose file…");
    auto* preview = find_button(parent_tabs, "Preview extraction");
    auto* save = find_button(parent_tabs, "Save region…");
    REQUIRE(summary != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(save != nullptr);

    choose->do_callback();
    CHECK_FALSE(save->active());
    preview->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("Preview only") != std::string_view::npos &&
               save->active();
    }));
    CHECK_FALSE(std::filesystem::exists(destination));
    save->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("Exact byte-for-byte readback verification: passed.") !=
               std::string_view::npos;
    }));
    CHECK(read_bytes(destination) == source_bytes);
    CHECK(read_bytes(source) == source_bytes);
    CHECK(std::string_view(summary->value()).find(directory.path().string()) == std::string_view::npos);
}

TEST_CASE("Binary inspector workspace invalidates an extraction preview when its range changes") {
    TemporaryDirectory directory;
    const auto source = directory.path() / "source.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << std::string(256U, 'x');
    }
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [source](bool) -> std::optional<std::filesystem::path> { return source; };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose = find_button(parent_tabs, "Choose file…");
    auto* preview = find_button(parent_tabs, "Preview extraction");
    auto* save = find_button(parent_tabs, "Save region…");
    auto* length = find_integer_input(parent_tabs, 1U);
    REQUIRE(summary != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(save != nullptr);
    REQUIRE(length != nullptr);

    choose->do_callback();
    preview->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("Preview only") != std::string_view::npos &&
               save->active();
    }));
    length->value("255");
    length->do_callback();
    CHECK_FALSE(save->active());
    CHECK(std::string_view(summary->value()).find("Inputs changed") != std::string_view::npos);
}

TEST_CASE("Binary inspector workspace rejects a source that changes after extraction preview") {
    TemporaryDirectory directory;
    const auto source = directory.path() / "source.bin";
    const auto destination = directory.path() / "stale-region.bin";
    {
        std::ofstream output(source, std::ios::binary);
        output << "first";
    }
    std::atomic<unsigned int> read_count{};
    nudglet::desktop::BinaryHexInspectorWorkspaceServices services;
    services.choose_input = [source](bool) -> std::optional<std::filesystem::path> { return source; };
    services.choose_destination = [destination]() -> std::optional<std::filesystem::path> {
        return destination;
    };
    services.read_file = [&](const std::filesystem::path&, std::size_t, std::stop_token,
                             std::string&) -> std::optional<std::string> {
        const auto current = read_count.fetch_add(1U, std::memory_order_relaxed);
        return current == 0U ? std::string("first") : std::string("other");
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::BinaryHexInspectorWorkspace workspace(parent_tabs, std::move(services));
    auto* summary = find_labeled_widget<Fl_Multiline_Output>(parent_tabs, "Operation report");
    auto* choose = find_button(parent_tabs, "Choose file…");
    auto* preview = find_button(parent_tabs, "Preview extraction");
    auto* save = find_button(parent_tabs, "Save region…");
    auto* length = find_integer_input(parent_tabs, 1U);
    REQUIRE(summary != nullptr);
    REQUIRE(choose != nullptr);
    REQUIRE(preview != nullptr);
    REQUIRE(save != nullptr);
    REQUIRE(length != nullptr);
    length->value("5");
    choose->do_callback();
    preview->do_callback();
    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("Preview only") != std::string_view::npos &&
               save->active();
    }));
    save->do_callback();

    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("source region changed after preview") !=
               std::string_view::npos;
    }));
    CHECK_FALSE(std::filesystem::exists(destination));
    CHECK(read_bytes(source) == "first");
}

} // namespace
