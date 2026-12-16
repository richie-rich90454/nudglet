// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/file_identity_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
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
                ("nudglet-file-identity-" + std::to_string(nonce) + "-" +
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

template <typename Widget>
[[nodiscard]] Widget* find_widget_impl(Fl_Group& group, std::string_view label,
                                       std::size_t requested, std::size_t& seen) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (auto* match = dynamic_cast<Widget*>(child);
            match != nullptr && (label.empty() ||
                (match->label() != nullptr && label == match->label()))) {
            if (seen++ == requested) return match;
        }
        if (auto* nested = dynamic_cast<Fl_Group*>(child); nested != nullptr) {
            if (auto* match = find_widget_impl<Widget>(*nested, label, requested, seen); match != nullptr)
                return match;
        }
    }
    return nullptr;
}

template <typename Widget>
[[nodiscard]] Widget* find_widget(Fl_Group& group, std::string_view label = {},
                                  std::size_t index = 0U) {
    std::size_t seen{};
    return find_widget_impl<Widget>(group, label, index, seen);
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

[[nodiscard]] nudglet::diagnostics::FileIdentityReport sample_report(const std::filesystem::path& path) {
    nudglet::diagnostics::FileIdentityReport report{
        path,
        nudglet::diagnostics::FileIdentityState::identified,
        "PDF document",
        {".pdf"},
        ".exe",
        true,
        "The file header does not match the filename extension."};
    report.structure_state = nudglet::diagnostics::FileIdentityStructureState::consistent;
    report.structure_explanation = "Bounded PDF header check completed.";
    report.declared_mime_type = "application/pdf";
    report.detected_mime_type = "application/pdf";
    report.mime_comparison_available = true;
    report.mime_mismatch = true;
    report.filename_indicators = {
        nudglet::diagnostics::FileIdentityNameIndicator::extension_mismatch,
        nudglet::diagnostics::FileIdentityNameIndicator::active_suffix_in_double_extension,
        nudglet::diagnostics::FileIdentityNameIndicator::bidirectional_control};
    return report;
}

[[nodiscard]] std::string_view widget_value(const Fl_Multiline_Input* input) {
    return input == nullptr || input->value() == nullptr ? std::string_view{} : input->value();
}

TEST_CASE("File identity workspace reads a local file and identifies signatures with a bounded header") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "cover.exe";
    {
        std::ofstream output(selected, std::ios::binary);
        output << "%PDF-1.7\n";
    }
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [selected] { return std::optional<std::filesystem::path>(selected); };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* report = find_widget<Fl_Multiline_Input>(parent_tabs, "Signature and structure findings");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(report != nullptr);

    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return widget_value(report).find("Detected format: PDF document") != std::string_view::npos; }));
    CHECK(widget_value(report).find("Extension mismatch: yes") != std::string_view::npos);
    CHECK(widget_value(report).find("File: cover.exe") != std::string_view::npos);
    CHECK(widget_value(report).find(directory.path().string()) == std::string_view::npos);
    CHECK(widget_value(report).find("full-file integrity, safety, or authenticity") != std::string_view::npos);
}

TEST_CASE("File identity workspace injects MIME inspection, enforces the byte bound, and safely displays filenames") {
    TemporaryDirectory directory;
    const std::string filename = std::string("invoice.pdf\xe2\x80\xae") + "exe@home";
    const auto selected = directory.path() / std::filesystem::u8path(filename);
    std::atomic<bool> path_forwarded{};
    std::atomic<bool> mime_forwarded{};
    std::atomic<bool> bound_forwarded{};
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [selected] { return std::optional<std::filesystem::path>(selected); };
    services.inspect = [&](const std::filesystem::path& path, std::string_view mime,
                           std::size_t maximum_header_bytes, std::stop_token cancellation)
        -> nudglet::OperationResult<nudglet::diagnostics::FileIdentityReport> {
        path_forwarded.store(path == selected, std::memory_order_release);
        mime_forwarded.store(mime == "application/pdf", std::memory_order_release);
        bound_forwarded.store(maximum_header_bytes ==
                                  nudglet::desktop::kFileIdentityWorkspaceMaximumHeaderBytes &&
                                  maximum_header_bytes == 512U && !cancellation.stop_requested(),
                              std::memory_order_release);
        return sample_report(path);
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* selected_label = find_widget<Fl_Box>(parent_tabs, "No file selected");
    auto* mime = find_widget<Fl_Input>(parent_tabs, "Declared MIME type");
    auto* report = find_widget<Fl_Multiline_Input>(parent_tabs, "Signature and structure findings");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(selected_label != nullptr);
    REQUIRE(mime != nullptr);
    REQUIRE(report != nullptr);

    choose->do_callback();
    mime->value("application/pdf");
    mime->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return widget_value(report).find("Detected format: PDF document") != std::string_view::npos; }));
    CHECK(path_forwarded.load(std::memory_order_acquire));
    CHECK(mime_forwarded.load(std::memory_order_acquire));
    CHECK(bound_forwarded.load(std::memory_order_acquire));
    CHECK(std::string_view(selected_label->label()).find(directory.path().string()) == std::string_view::npos);
    CHECK(std::string_view(selected_label->label()).find("\\u202E") != std::string_view::npos);
    CHECK(std::string_view(selected_label->label()).find("\\x40") != std::string_view::npos);
    CHECK(widget_value(report).find(directory.path().string()) == std::string_view::npos);
    CHECK(widget_value(report).find("MIME mismatch: yes") != std::string_view::npos);
    CHECK(widget_value(report).find("active_suffix_in_double_extension") != std::string_view::npos);
}

TEST_CASE("File identity workspace rejects paths beyond its bound before invoking inspection") {
    TemporaryDirectory directory;
    const auto too_long = directory.path() / std::string(
        nudglet::desktop::kFileIdentityWorkspaceMaximumPathBytes + 1U, 'x');
    std::atomic<std::size_t> inspections{};
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [too_long] { return std::optional<std::filesystem::path>(too_long); };
    services.inspect = [&](const std::filesystem::path&, std::string_view, std::size_t, std::stop_token)
        -> nudglet::OperationResult<nudglet::diagnostics::FileIdentityReport> {
        inspections.fetch_add(1U, std::memory_order_release);
        return sample_report(too_long);
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* status = find_widget<Fl_Box>(parent_tabs, "Choose one local file to inspect.");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(status != nullptr);

    choose->do_callback();
    CHECK(std::string_view(status->label()).find("16 KiB path limit") != std::string_view::npos);
    inspect->do_callback();
    CHECK(inspections.load(std::memory_order_acquire) == 0U);
}

TEST_CASE("File identity workspace reports safe errors without exposing paths or exception text") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "private-file.exe";
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [selected] { return std::optional<std::filesystem::path>(selected); };
    services.inspect = [selected](const std::filesystem::path&, std::string_view, std::size_t, std::stop_token)
        -> nudglet::OperationResult<nudglet::diagnostics::FileIdentityReport> {
        return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                       "private diagnostics at " + selected.string() + " SECRET-DETAIL"};
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* report = find_widget<Fl_Multiline_Input>(parent_tabs, "Signature and structure findings");
    auto* status = find_widget<Fl_Box>(parent_tabs, "Choose one local file to inspect.");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(report != nullptr);
    REQUIRE(status != nullptr);
    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("could not be read completely") != std::string_view::npos; }));
    CHECK(widget_value(report).empty());
    CHECK(std::string_view(status->label()).find(directory.path().string()) == std::string_view::npos);
    CHECK(std::string_view(status->label()).find("SECRET-DETAIL") == std::string_view::npos);
}

TEST_CASE("File identity workspace cancellation discards an in-flight result") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "slow.pdf";
    std::atomic<bool> started{};
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [selected] { return std::optional<std::filesystem::path>(selected); };
    services.inspect = [&](const std::filesystem::path& path, std::string_view, std::size_t,
                           std::stop_token cancellation)
        -> nudglet::OperationResult<nudglet::diagnostics::FileIdentityReport> {
        started.store(true, std::memory_order_release);
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return nudglet::OperationError{nudglet::OperationErrorCode::cancelled, path.string()};
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* cancel = find_widget<Fl_Button>(parent_tabs, "Cancel inspection");
    auto* report = find_widget<Fl_Multiline_Input>(parent_tabs, "Signature and structure findings");
    auto* status = find_widget<Fl_Box>(parent_tabs, "Choose one local file to inspect.");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(report != nullptr);
    REQUIRE(status != nullptr);

    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return started.load(std::memory_order_acquire) && cancel->active(); }));
    cancel->do_callback();
    REQUIRE(pump_until([&] { return std::string_view(status->label()).find("No report was retained") != std::string_view::npos; }));
    CHECK(widget_value(report).empty());
    CHECK(std::string_view(status->label()).find(directory.path().string()) == std::string_view::npos);
}

TEST_CASE("File identity workspace clear invalidates a stale in-flight report") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "stale.pdf";
    std::atomic<bool> started{};
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [selected] { return std::optional<std::filesystem::path>(selected); };
    services.inspect = [&](const std::filesystem::path& path, std::string_view, std::size_t,
                           std::stop_token cancellation)
        -> nudglet::OperationResult<nudglet::diagnostics::FileIdentityReport> {
        started.store(true, std::memory_order_release);
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        return sample_report(path);
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* cancel = find_widget<Fl_Button>(parent_tabs, "Cancel inspection");
    auto* clear = find_widget<Fl_Button>(parent_tabs, "Clear");
    auto* report = find_widget<Fl_Multiline_Input>(parent_tabs, "Signature and structure findings");
    auto* status = find_widget<Fl_Box>(parent_tabs, "Choose one local file to inspect.");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(clear != nullptr);
    REQUIRE(report != nullptr);
    REQUIRE(status != nullptr);

    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return started.load(std::memory_order_acquire); }));
    clear->do_callback();
    // Clear also removes the selected path, so the inspect button correctly stays disabled;
    // the cancel button tracks the in-flight run and deactivates once the worker has finished.
    REQUIRE(pump_until([&] { return !cancel->active(); }));
    CHECK(widget_value(report).empty());
    CHECK(std::string_view(status->label()).find("Choose one local file") != std::string_view::npos);
    CHECK(std::string_view(status->label()).find(directory.path().string()) == std::string_view::npos);
}

TEST_CASE("File identity workspace clears a displayed report when declared MIME input changes") {
    TemporaryDirectory directory;
    const auto selected = directory.path() / "mime.pdf";
    nudglet::desktop::FileIdentityWorkspaceServices services;
    services.choose_file = [selected] { return std::optional<std::filesystem::path>(selected); };
    services.inspect = [](const std::filesystem::path& path, std::string_view, std::size_t, std::stop_token)
        -> nudglet::OperationResult<nudglet::diagnostics::FileIdentityReport> {
        return sample_report(path);
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::FileIdentityWorkspace workspace(parent_tabs, std::move(services));
    auto* choose = find_widget<Fl_Button>(parent_tabs, "Choose a local file…");
    auto* inspect = find_widget<Fl_Button>(parent_tabs, "Inspect locally");
    auto* mime = find_widget<Fl_Input>(parent_tabs, "Declared MIME type");
    auto* report = find_widget<Fl_Multiline_Input>(parent_tabs, "Signature and structure findings");
    REQUIRE(choose != nullptr);
    REQUIRE(inspect != nullptr);
    REQUIRE(mime != nullptr);
    REQUIRE(report != nullptr);
    choose->do_callback();
    inspect->do_callback();
    REQUIRE(pump_until([&] { return widget_value(report).find("Detected format: PDF document") != std::string_view::npos; }));

    mime->value("application/octet-stream");
    mime->do_callback();
    CHECK(widget_value(report).empty());
}

} // namespace
