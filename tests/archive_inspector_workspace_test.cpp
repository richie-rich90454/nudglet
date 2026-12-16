// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/archive_inspector_workspace.h"

#include "nudglet/diagnostics/archive_inspector.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Int_Input.H>
#include <FL/Fl_Multi_Browser.H>
#include <FL/Fl_Multiline_Output.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

namespace archive = nudglet::diagnostics;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::ArchiveExtractionOptions;
using nudglet::diagnostics::ArchiveExtractionReport;
using nudglet::diagnostics::ArchiveInspectorOptions;
using nudglet::diagnostics::ArchiveInspectorReport;
using nudglet::desktop::ArchiveInspectorWorkspace;
using nudglet::desktop::ArchiveInspectorWorkspaceDependencies;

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

void set_octal(std::array<char, 512U>& header, std::size_t offset, std::size_t length,
               std::uint64_t value) {
    for (std::size_t index = length; index > 0U; --index) {
        if (index == length) header[offset + index - 1U] = '\0';
        else {
            header[offset + index - 1U] = static_cast<char>('0' + (value & 7U));
            value >>= 3U;
        }
    }
}

using TarEntry = std::pair<std::string_view, std::string_view>;

[[nodiscard]] std::vector<std::byte> make_tar(std::span<const TarEntry> entries) {
    std::vector<std::byte> bytes;
    for (const auto& [path, content] : entries) {
        if (path.size() > 100U) throw std::invalid_argument("test TAR member path is too long");
        std::array<char, 512U> header{};
        std::memcpy(header.data(), path.data(), path.size());
        set_octal(header, 100U, 8U, 0644U);
        set_octal(header, 108U, 8U, 0U);
        set_octal(header, 116U, 8U, 0U);
        set_octal(header, 124U, 12U, content.size());
        set_octal(header, 136U, 12U, 0U);
        for (std::size_t index = 148U; index < 156U; ++index) header[index] = ' ';
        header[156U] = '0';
        std::memcpy(header.data() + 257U, "ustar", 5U);
        std::memcpy(header.data() + 263U, "00", 2U);
        std::uint64_t checksum{};
        for (const unsigned char byte : header) checksum += byte;
        auto value = checksum;
        for (std::size_t index = 155U; index > 147U; --index) {
            if (index == 155U) header[index] = ' ';
            else if (index == 154U) header[index] = '\0';
            else {
                header[index] = static_cast<char>('0' + (value & 7U));
                value >>= 3U;
            }
        }
        for (const char byte : header) bytes.push_back(static_cast<std::byte>(static_cast<unsigned char>(byte)));
        for (const unsigned char byte : content) bytes.push_back(static_cast<std::byte>(byte));
        while ((bytes.size() % 512U) != 0U) bytes.push_back(std::byte{});
    }
    bytes.insert(bytes.end(), 1024U, std::byte{});
    return bytes;
}

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = root / ("nudglet-archive-inspector-ui-" + std::to_string(stamp) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create archive workspace test directory", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique archive workspace test directory");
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
    // Inspect/extract modes: 0 calls the real core, 1 waits for cancellation, 2 returns an error.
    std::atomic<int> inspect_mode{};
    std::atomic<int> extract_mode{};
    std::atomic<int> read_mode{}; // 0 returns bounded fixture bytes; 2 returns a scripted read error.
    std::atomic<int> archive_picker_calls{};
    std::atomic<int> destination_picker_calls{};
    std::atomic<int> read_calls{};
    std::atomic<int> inspect_calls{};
    std::atomic<int> extract_calls{};
    std::atomic<std::uint64_t> observed_maximum_entries{};
    std::atomic<std::uint64_t> observed_maximum_expanded_bytes{};
    std::vector<std::byte> archive_bytes;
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

class ArchiveWorkspaceHarness final {
public:
    explicit ArchiveWorkspaceHarness(std::vector<std::byte> bytes)
        : tabs(0, 0, 1200, 900), archive_path(directory.path() / "sample.tar"),
          destination_path(directory.path() / "output"), script(std::make_shared<Script>()) {
        script->archive_bytes = std::move(bytes);
        std::filesystem::create_directory(destination_path);
        {
            std::ofstream archive_file(archive_path, std::ios::binary);
            archive_file.write(reinterpret_cast<const char*>(script->archive_bytes.data()),
                               static_cast<std::streamsize>(script->archive_bytes.size()));
            if (!archive_file) throw std::runtime_error("could not create archive workspace fixture");
        }

        ArchiveInspectorWorkspaceDependencies dependencies;
        const auto selected_archive = archive_path;
        const auto selected_destination = destination_path;
        const auto injected_script = script;
        dependencies.choose_archive = [injected_script, selected_archive](std::string&) {
            injected_script->archive_picker_calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(selected_archive);
        };
        dependencies.choose_destination = [injected_script, selected_destination](std::string&) {
            injected_script->destination_picker_calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(selected_destination);
        };
        dependencies.read_archive = [injected_script](const std::filesystem::path&, std::size_t maximum_bytes,
                                                       std::stop_token token)
            -> nudglet::OperationResult<std::vector<std::byte>> {
            injected_script->read_calls.fetch_add(1, std::memory_order_relaxed);
            if (token.stop_requested()) {
                return OperationError{OperationErrorCode::cancelled, "scripted archive read cancellation"};
            }
            if (injected_script->read_mode.load(std::memory_order_relaxed) == 2) {
                return OperationError{OperationErrorCode::io_error, "scripted archive read failure"};
            }
            if (injected_script->archive_bytes.size() > maximum_bytes) {
                return OperationError{OperationErrorCode::invalid_input, "archive input exceeds the supplied bound"};
            }
            return injected_script->archive_bytes;
        };
        dependencies.inspect_archive = [injected_script](std::span<const std::byte> archive_bytes,
                                                          const ArchiveInspectorOptions& options,
                                                          std::stop_token token)
            -> nudglet::OperationResult<ArchiveInspectorReport> {
            injected_script->inspect_calls.fetch_add(1, std::memory_order_relaxed);
            injected_script->observed_maximum_entries.store(options.maximum_entries,
                                                             std::memory_order_relaxed);
            injected_script->observed_maximum_expanded_bytes.store(options.maximum_expanded_bytes,
                                                                    std::memory_order_relaxed);
            const int mode = injected_script->inspect_mode.load(std::memory_order_relaxed);
            if (mode == 1) {
                while (!token.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return OperationError{OperationErrorCode::cancelled, "scripted inspection cancellation"};
            }
            if (mode == 2) {
                return OperationError{OperationErrorCode::invalid_input, "scripted archive inspection failure"};
            }
            return archive::inspect_archive(archive_bytes, options, token);
        };
        dependencies.extract_archive_entries = [injected_script](
            std::span<const std::byte> archive_bytes, std::span<const std::size_t> indexes,
            const std::filesystem::path& destination, const ArchiveExtractionOptions& options,
            std::stop_token token) -> nudglet::OperationResult<ArchiveExtractionReport> {
            injected_script->extract_calls.fetch_add(1, std::memory_order_relaxed);
            const int mode = injected_script->extract_mode.load(std::memory_order_relaxed);
            if (mode == 1) {
                while (!token.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return OperationError{OperationErrorCode::cancelled, "scripted extraction cancellation"};
            }
            if (mode == 2) {
                return OperationError{OperationErrorCode::io_error, "scripted extraction failure"};
            }
            return archive::extract_archive_entries(archive_bytes, indexes, destination, options, token);
        };

        workspace = std::make_unique<ArchiveInspectorWorkspace>(tabs, std::move(dependencies));
        REQUIRE(tabs.children() == 1);
        page = dynamic_cast<Fl_Group*>(tabs.child(0));
        REQUIRE(page != nullptr);
    }

    void select_archive() {
        auto* choose = find_widget<Fl_Button>(*page, "Choose archive");
        REQUIRE(choose != nullptr);
        choose->do_callback();
        REQUIRE(script->archive_picker_calls.load(std::memory_order_relaxed) > 0);
    }

    void inspect_archive() {
        auto* inspect = find_widget<Fl_Button>(*page, "Inspect archive");
        auto* cancel = find_widget<Fl_Button>(*page, "Cancel");
        REQUIRE(inspect != nullptr);
        REQUIRE(cancel != nullptr);
        // Every inspect attempt starts by reading the archive; a scripted read failure correctly
        // returns before the inspect service runs, so completion is keyed on the read call.
        const int expected = script->read_calls.load(std::memory_order_relaxed) + 1;
        inspect->do_callback();
        REQUIRE(pump_until([&] {
            return script->read_calls.load(std::memory_order_relaxed) >= expected && !cancel->active();
        }));
    }

    void select_destination() {
        auto* choose = find_widget<Fl_Button>(*page, "Choose folder");
        REQUIRE(choose != nullptr);
        choose->do_callback();
        REQUIRE(script->destination_picker_calls.load(std::memory_order_relaxed) > 0);
    }

    TemporaryDirectory directory;
    Fl_Tabs tabs;
    std::filesystem::path archive_path;
    std::filesystem::path destination_path;
    std::shared_ptr<Script> script;
    std::unique_ptr<ArchiveInspectorWorkspace> workspace;
    Fl_Group* page{};
};

[[nodiscard]] std::string read_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) throw std::runtime_error("could not read archive workspace test output");
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

[[nodiscard]] std::vector<std::byte> sample_archive() {
    const std::array<TarEntry, 2U> entries{{
        {"folder/note.txt", "safe content"},
        {"../escape.txt", "blocked content"},
    }};
    return make_tar(entries);
}

} // namespace

TEST_CASE("Archive Inspector enforces UI bounds and extracts only selected safe verified entries") {
    const auto archive_bytes = sample_archive();
    ArchiveWorkspaceHarness harness(archive_bytes);
    harness.select_archive();

    std::vector<Fl_Int_Input*> limits;
    collect_widgets(*harness.page, limits);
    REQUIRE(limits.size() == 2U);
    auto* inspect = find_widget<Fl_Button>(*harness.page, "Inspect archive");
    auto* entries = find_widget<Fl_Multi_Browser>(*harness.page);
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel");
    auto* select_page = find_widget<Fl_Button>(*harness.page, "Select extractable page");
    auto* extract = find_widget<Fl_Button>(*harness.page, "Extract selected");
    auto* destination = find_widget<Fl_Input>(*harness.page, "Existing output folder");
    auto* summary = find_widget<Fl_Multiline_Output>(*harness.page);
    REQUIRE(inspect != nullptr);
    REQUIRE(entries != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(select_page != nullptr);
    REQUIRE(extract != nullptr);
    REQUIRE(destination != nullptr);
    REQUIRE(summary != nullptr);

    limits[0]->value("0");
    inspect->do_callback();
    CHECK(harness.script->read_calls.load(std::memory_order_relaxed) == 0);
    CHECK(harness.script->inspect_calls.load(std::memory_order_relaxed) == 0);
    limits[0]->value("100001");
    limits[1]->value("512");
    inspect->do_callback();
    CHECK(harness.script->read_calls.load(std::memory_order_relaxed) == 0);
    CHECK(harness.script->inspect_calls.load(std::memory_order_relaxed) == 0);
    limits[0]->value("50000");
    limits[1]->value("0");
    inspect->do_callback();
    CHECK(harness.script->read_calls.load(std::memory_order_relaxed) == 0);
    CHECK(harness.script->inspect_calls.load(std::memory_order_relaxed) == 0);

    limits[1]->value("512");
    harness.inspect_archive();
    CHECK(harness.script->read_calls.load(std::memory_order_relaxed) == 1);
    CHECK(harness.script->observed_maximum_entries.load(std::memory_order_relaxed) == 50000U);
    CHECK(harness.script->observed_maximum_expanded_bytes.load(std::memory_order_relaxed) == (512ULL << 20U));
    CHECK(entries->size() == 2);
    REQUIRE(entries->text(1) != nullptr);
    REQUIRE(entries->text(2) != nullptr);
    CHECK(std::string_view(entries->text(1)).find("folder/note.txt") != std::string_view::npos);
    CHECK(std::string_view(entries->text(1)).find("verified=12") != std::string_view::npos);
    CHECK(std::string_view(entries->text(2)).find("[!] 1") != std::string_view::npos);
    CHECK(std::string_view(entries->text(2)).find("[unsafe path]") != std::string_view::npos);
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("Integrity coverage: complete") != std::string_view::npos);

    harness.select_destination();
    REQUIRE(destination->value() != nullptr);
    CHECK(std::string_view(destination->value()).find(harness.destination_path.string()) != std::string_view::npos);
    CHECK_FALSE(std::filesystem::exists(harness.destination_path / "folder" / "note.txt"));
    CHECK(harness.script->extract_calls.load(std::memory_order_relaxed) == 0);
    select_page->do_callback();
    CHECK(entries->selected(1) != 0);
    CHECK(entries->selected(2) == 0);
    extract->do_callback();
    REQUIRE(pump_until([&] {
        return std::filesystem::exists(harness.destination_path / "folder" / "note.txt") &&
               !cancel->active();
    }));
    CHECK(harness.script->extract_calls.load(std::memory_order_relaxed) == 1);
    CHECK(read_file(harness.destination_path / "folder" / "note.txt") == "safe content");
    CHECK_FALSE(std::filesystem::exists(harness.directory.path() / "escape.txt"));
    CHECK(read_file(harness.archive_path) == std::string(
        reinterpret_cast<const char*>(archive_bytes.data()), archive_bytes.size()));
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("Files written: 1") != std::string_view::npos);
}

TEST_CASE("Archive Inspector never replaces a selected extraction destination") {
    ArchiveWorkspaceHarness harness(sample_archive());
    harness.select_archive();
    harness.inspect_archive();
    harness.select_destination();

    const auto existing_path = harness.destination_path / "folder" / "note.txt";
    std::filesystem::create_directories(existing_path.parent_path());
    {
        std::ofstream existing(existing_path, std::ios::binary);
        existing << "pre-existing user data";
        REQUIRE(existing.good());
    }
    auto* entries = find_widget<Fl_Multi_Browser>(*harness.page);
    auto* extract = find_widget<Fl_Button>(*harness.page, "Extract selected");
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel");
    auto* summary = find_widget<Fl_Multiline_Output>(*harness.page);
    REQUIRE(entries != nullptr);
    REQUIRE(extract != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(summary != nullptr);

    entries->select(1, 1);
    entries->do_callback();
    extract->do_callback();
    REQUIRE(pump_until([&] {
        return harness.script->extract_calls.load(std::memory_order_relaxed) == 1 && !cancel->active();
    }));
    CHECK(read_file(existing_path) == "pre-existing user data");
    CHECK_FALSE(std::filesystem::exists(harness.directory.path() / "escape.txt"));
    REQUIRE(summary->value() != nullptr);
    CHECK((std::string_view(summary->value()).find("already exists") != std::string_view::npos ||
           std::string_view(summary->value()).find("existing") != std::string_view::npos));
}

TEST_CASE("Archive Inspector returns bounded read and inspection failures without listing entries") {
    ArchiveWorkspaceHarness harness(sample_archive());
    harness.select_archive();
    harness.script->read_mode.store(2, std::memory_order_relaxed);
    harness.inspect_archive();
    auto* entries = find_widget<Fl_Multi_Browser>(*harness.page);
    auto* summary = find_widget<Fl_Multiline_Output>(*harness.page);
    REQUIRE(entries != nullptr);
    REQUIRE(summary != nullptr);
    CHECK(entries->size() == 0);
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("scripted archive read failure") != std::string_view::npos);
    CHECK(harness.script->inspect_calls.load(std::memory_order_relaxed) == 0);

    harness.script->read_mode.store(0, std::memory_order_relaxed);
    harness.script->inspect_mode.store(2, std::memory_order_relaxed);
    harness.inspect_archive();
    CHECK(entries->size() == 0);
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("scripted archive inspection failure") != std::string_view::npos);
}

TEST_CASE("Archive Inspector cancellation discards a partial inspection report") {
    ArchiveWorkspaceHarness harness(sample_archive());
    harness.select_archive();
    harness.script->inspect_mode.store(1, std::memory_order_relaxed);
    auto* inspect = find_widget<Fl_Button>(*harness.page, "Inspect archive");
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel");
    auto* entries = find_widget<Fl_Multi_Browser>(*harness.page);
    auto* summary = find_widget<Fl_Multiline_Output>(*harness.page);
    REQUIRE(inspect != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(entries != nullptr);
    REQUIRE(summary != nullptr);

    const int expected = harness.script->inspect_calls.load(std::memory_order_relaxed) + 1;
    inspect->do_callback();
    REQUIRE(pump_until([&] {
        return harness.script->inspect_calls.load(std::memory_order_relaxed) >= expected && cancel->active();
    }));
    cancel->do_callback();
    REQUIRE(pump_until([&] { return !cancel->active(); }));
    CHECK(entries->size() == 0);
    CHECK(harness.script->extract_calls.load(std::memory_order_relaxed) == 0);
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("scripted inspection cancellation") != std::string_view::npos);
}

