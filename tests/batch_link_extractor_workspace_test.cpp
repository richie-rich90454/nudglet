// SPDX-License-Identifier: GPL-3.0-only
#include "../app/desktop/batch_link_extractor_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <atomic>
#include <cstddef>
#include <filesystem>
#include <functional>
#include <mutex>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

namespace links = nudglet::diagnostics;
using nudglet::desktop::BatchLinkExtractorWorkspace;
using nudglet::desktop::BatchLinkExtractorWorkspaceOptions;

Fl_Widget* find_label(Fl_Group& group, std::string_view label) {
    for (int index = 0; index < group.children(); ++index) {
        auto* child = group.child(index);
        if (child->label() != nullptr && label == child->label()) return child;
        if (auto* nested = dynamic_cast<Fl_Group*>(child)) {
            if (auto* match = find_label(*nested, label)) return match;
        }
    }
    return nullptr;
}

template <typename Widget>
Widget& widget(Fl_Group& group, std::string_view label) {
    auto* found = find_label(group, label);
    REQUIRE(found != nullptr);
    auto* typed = dynamic_cast<Widget*>(found);
    REQUIRE(typed != nullptr);
    return *typed;
}

std::string status_text(Fl_Tabs& tabs) {
    for (int index = 0; index < tabs.children(); ++index) {
        auto* child = tabs.child(index);
        if (auto* group = dynamic_cast<Fl_Group*>(child)) {
            for (int nested_index = 0; nested_index < group->children(); ++nested_index) {
                auto* nested = group->child(nested_index);
                if (auto* box = dynamic_cast<Fl_Box*>(nested);
                    box != nullptr && box->label() != nullptr &&
                    std::string_view(box->label()).starts_with("Status: ")) {
                    return box->label();
                }
            }
        }
    }
    return {};
}

bool wait_until(const std::function<bool()>& condition,
                std::chrono::milliseconds timeout = std::chrono::seconds(4)) {
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
        Fl::check();
        if (condition()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Fl::check();
    return condition();
}

struct WorkspaceFixture {
    explicit WorkspaceFixture(BatchLinkExtractorWorkspaceOptions options = {})
        : tabs(0, 0, 900, 760), workspace(tabs, std::move(options)) {}

    Fl_Tabs tabs;
    BatchLinkExtractorWorkspace workspace;
};

void choose_pasted_text(Fl_Tabs& tabs, std::string_view text) {
    auto& mode = widget<Fl_Choice>(tabs, "Source");
    mode.value(1);
    mode.do_callback();
    auto& input = widget<Fl_Multiline_Input>(tabs, "Text to scan");
    const std::string owned(text);
    input.value(owned.c_str());
}

bool extraction_finished(Fl_Tabs& tabs) {
    return widget<Fl_Button>(tabs, "Extract links").active();
}

TEST_CASE("Batch Link Extractor desktop scans pasted text and exports each chosen format") {
    std::mutex clipboard_mutex;
    std::vector<std::string> clipboard;
    BatchLinkExtractorWorkspaceOptions options;
    options.write_clipboard = [&](std::string_view text) {
        std::lock_guard lock(clipboard_mutex);
        clipboard.emplace_back(text);
    };
    WorkspaceFixture fixture(std::move(options));
    const std::string pasted =
        "Keep https://EXAMPLE.com:443/docs?utm_source=mail and https://example.com/docs";
    choose_pasted_text(fixture.tabs, pasted);
    widget<Fl_Button>(fixture.tabs, "Extract links").do_callback();

    REQUIRE(wait_until([&] { return extraction_finished(fixture.tabs); }));
    CHECK(std::string(widget<Fl_Multiline_Input>(fixture.tabs, "Extraction summary").value())
              .find("Unique links: 1") != std::string::npos);
    auto& format = widget<Fl_Choice>(fixture.tabs, "Export format");
    auto& copy = widget<Fl_Button>(fixture.tabs, "Copy export…");
    REQUIRE(copy.active());

    const std::vector<std::string_view> expected{
        "https://example.com/docs\n",
        "url,occurrences,first_source,first_byte_offset\r\n",
        "\"links\":[",
        "- <https://example.com/docs>",
    };
    for (int index = 0; index < 4; ++index) {
        format.value(index);
        copy.do_callback();
        std::lock_guard lock(clipboard_mutex);
        REQUIRE(clipboard.size() == static_cast<std::size_t>(index + 1));
        CHECK(clipboard.back().find(expected[static_cast<std::size_t>(index)]) != std::string::npos);
    }
    CHECK(status_text(fixture.tabs).starts_with("Status: Copied "));
}

TEST_CASE("Batch Link Extractor desktop limits pasted data and selected file count") {
    std::atomic_size_t extraction_calls{};
    std::vector<std::filesystem::path> selection;
    BatchLinkExtractorWorkspaceOptions options;
    options.maximum_pasted_text_bytes = 8U;
    options.choose_files = [&selection] {
        return nudglet::OperationResult<std::vector<std::filesystem::path>>(selection);
    };
    selection.reserve(links::kBatchLinkMaximumSources + 1U);
    for (std::size_t index = 0U; index <= links::kBatchLinkMaximumSources; ++index) {
        selection.emplace_back("links-" + std::to_string(index) + ".txt");
    }
    options.extract_text = [&](std::span<const links::BatchLinkTextSource> sources,
                               std::stop_token token) {
        extraction_calls.fetch_add(1U);
        return links::extract_batch_links(sources, {}, token);
    };
    WorkspaceFixture fixture(std::move(options));

    widget<Fl_Button>(fixture.tabs, "Choose text files…").do_callback();
    CHECK(status_text(fixture.tabs).find("256") != std::string::npos);

    selection.assign(1U, std::filesystem::path(std::string(links::kBatchLinkMaximumPathBytes + 1U, 'x')));
    widget<Fl_Button>(fixture.tabs, "Choose text files…").do_callback();
    CHECK(status_text(fixture.tabs).find("4 KiB path limit") != std::string::npos);

    choose_pasted_text(fixture.tabs, "123456789");
    widget<Fl_Button>(fixture.tabs, "Extract links").do_callback();
    CHECK(extraction_calls.load() == 0U);
    CHECK(status_text(fixture.tabs).find("size limit") != std::string::npos);
}

TEST_CASE("Batch Link Extractor desktop hides local paths from the review and structured exports") {
    const std::filesystem::path selected_path = "private-folder/account-links.txt";
    const auto path_bytes = selected_path.u8string();
    const std::string source_name(reinterpret_cast<const char*>(path_bytes.data()), path_bytes.size());
    BatchLinkExtractorWorkspaceOptions options;
    options.choose_files = [selected_path] {
        return nudglet::OperationResult<std::vector<std::filesystem::path>>(
            std::vector<std::filesystem::path>{selected_path});
    };
    options.extract_files = [source_name](std::span<const std::filesystem::path> paths,
                                          std::stop_token token) {
        if (paths.size() != 1U) {
            return nudglet::OperationResult<links::BatchLinkReport>(nudglet::OperationError{
                nudglet::OperationErrorCode::invalid_input, "Unexpected source count."});
        }
        const std::vector<links::BatchLinkTextSource> source{{source_name, "https://example.com/private"}};
        return links::extract_batch_links(source, {}, token);
    };
    std::string clipboard;
    options.write_clipboard = [&](std::string_view text) { clipboard.assign(text); };
    WorkspaceFixture fixture(std::move(options));

    widget<Fl_Button>(fixture.tabs, "Choose text files…").do_callback();
    auto& source_list = widget<Fl_Browser>(fixture.tabs, "Selected local files");
    REQUIRE(source_list.size() == 1);
    CHECK(std::string(source_list.text(1)).find("account-links.txt") != std::string::npos);
    CHECK(std::string(source_list.text(1)).find("private-folder") == std::string::npos);
    widget<Fl_Button>(fixture.tabs, "Extract links").do_callback();
    REQUIRE(wait_until([&] { return extraction_finished(fixture.tabs); }));

    widget<Fl_Choice>(fixture.tabs, "Export format").value(2);
    widget<Fl_Button>(fixture.tabs, "Copy export…").do_callback();
    CHECK(clipboard.find("private-folder/account-links.txt") == std::string::npos);
    CHECK(clipboard.find("selected-file-1") != std::string::npos);
    CHECK(status_text(fixture.tabs).starts_with("Status: Copied "));
}

TEST_CASE("Batch Link Extractor desktop reports sanitized failures and discards cancelled results") {
    BatchLinkExtractorWorkspaceOptions failing_options;
    failing_options.extract_text = [](std::span<const links::BatchLinkTextSource>, std::stop_token) {
        return nudglet::OperationResult<links::BatchLinkReport>(nudglet::OperationError{
            nudglet::OperationErrorCode::permission_denied,
            "Cannot read C:\\private\\user\\links.txt"});
    };
    WorkspaceFixture failing_fixture(std::move(failing_options));
    choose_pasted_text(failing_fixture.tabs, "https://example.com/");
    widget<Fl_Button>(failing_fixture.tabs, "Extract links").do_callback();
    REQUIRE(wait_until([&] { return extraction_finished(failing_fixture.tabs); }));
    const auto failure_status = status_text(failing_fixture.tabs);
    CHECK(failure_status.find("private") == std::string::npos);
    CHECK(std::string(widget<Fl_Multiline_Input>(failing_fixture.tabs,
        "Extraction summary").value()).empty());

    std::atomic_bool entered{};
    BatchLinkExtractorWorkspaceOptions cancelling_options;
    cancelling_options.extract_text = [&](std::span<const links::BatchLinkTextSource>,
                                          std::stop_token token) {
        entered.store(true);
        while (!token.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        links::BatchLinkReport partial;
        partial.sources_processed = 1U;
        partial.candidates_seen = 1U;
        partial.links.push_back({"https://partial.example/", 1U, "pasted-text", 0U});
        return nudglet::OperationResult<links::BatchLinkReport>(std::move(partial));
    };
    WorkspaceFixture cancelling_fixture(std::move(cancelling_options));
    choose_pasted_text(cancelling_fixture.tabs, "https://partial.example/");
    widget<Fl_Button>(cancelling_fixture.tabs, "Extract links").do_callback();
    REQUIRE(wait_until([&] { return entered.load(); }));
    widget<Fl_Button>(cancelling_fixture.tabs, "Cancel").do_callback();
    REQUIRE(wait_until([&] { return extraction_finished(cancelling_fixture.tabs); }));
    CHECK(std::string(widget<Fl_Multiline_Input>(cancelling_fixture.tabs,
        "Extraction summary").value()).empty());
    CHECK(status_text(cancelling_fixture.tabs).find("cancelled") != std::string::npos);
}

} // namespace
