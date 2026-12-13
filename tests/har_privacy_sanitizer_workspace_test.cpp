// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/har_privacy_sanitizer_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::HarPrivacySanitizerOptions;
using nudglet::diagnostics::HarPrivacySanitizerReport;
using nudglet::diagnostics::sanitize_har_privacy;
using nudglet::desktop::HarPrivacySanitizerWorkspace;
using nudglet::desktop::HarPrivacySanitizerWorkspaceDependencies;

const std::string kSampleHar = R"json({
  "log": {
    "version": "1.2",
    "creator": {"name": "Nudglet workspace test", "version": "1"},
    "entries": [{
      "startedDateTime": "2026-12-08T10:11:12.000Z",
      "time": 37,
      "request": {
        "method": "POST",
        "url": "https://example.test/submit?access_token=from-url&debug=trace-42&email=person%40example.test",
        "headers": [
          {"name": "Authorization", "value": "Bearer request-secret-value"},
          {"name": "Cookie", "value": "sid=session-cookie-value"},
          {"name": "X-Debug-Label", "value": "ready"}
        ],
        "queryString": [
          {"name": "access_token", "value": "from-har-query"},
          {"name": "debug", "value": "keep-this-debug-value"},
          {"name": "contact", "value": "person@example.test"}
        ],
        "postData": {
          "mimeType": "application/json; charset=utf-8",
          "text": "{\"password\":\"body-password-value\",\"debug\":\"trace-42\",\"contact\":\"person@example.test\",\"note\":\"Call +1 (415) 555-2671\"}"
        }
      },
      "response": {
        "status": 201,
        "statusText": "Created",
        "headers": [{"name": "Set-Cookie", "value": "sid=response-cookie-value; HttpOnly"}],
        "content": {"size": 10, "mimeType": "text/plain", "text": "ready"}
      },
      "timings": {"send": 0, "wait": 31, "receive": 6}
    }]
  }
})json";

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

class TemporaryDirectory final {
public:
    TemporaryDirectory() {
        const auto root = std::filesystem::temp_directory_path();
        for (unsigned int attempt = 0U; attempt < 32U; ++attempt) {
            const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
            path_ = root / ("nudglet-har-privacy-ui-" + std::to_string(stamp) + "-" +
                            std::to_string(attempt));
            std::error_code error;
            if (std::filesystem::create_directory(path_, error)) return;
            if (error && error != std::errc::file_exists) {
                throw std::filesystem::filesystem_error("create HAR workspace test directory", path_, error);
            }
        }
        throw std::runtime_error("could not reserve a unique HAR workspace test directory");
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
    // 0 delegates to the production sanitizer, 1 waits for cancellation, and 2 returns an error.
    std::atomic<int> sanitize_mode{};
    std::atomic<int> sanitize_calls{};
    std::atomic<bool> received_default_email_setting{};
    std::atomic<bool> received_default_telephone_setting{};
    std::atomic<int> input_picker_calls{};
    std::atomic<int> output_picker_calls{};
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

class HarWorkspaceHarness final {
public:
    HarWorkspaceHarness()
        : tabs(0, 0, 1200, 900), source_path(directory.path() / "source.har"),
          output_path(directory.path() / "sanitized-copy.har"), script(std::make_shared<Script>()) {
        std::ofstream source(source_path, std::ios::binary);
        source.write(kSampleHar.data(), static_cast<std::streamsize>(kSampleHar.size()));
        if (!source) throw std::runtime_error("could not create HAR workspace fixture");
        source.close();

        HarPrivacySanitizerWorkspaceDependencies dependencies;
        const auto selected_source = source_path;
        const auto selected_output = output_path;
        const auto injected_script = script;
        dependencies.choose_input = [injected_script, selected_source](std::string&) {
            injected_script->input_picker_calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(selected_source);
        };
        dependencies.choose_output = [injected_script, selected_output](const std::filesystem::path&,
                                                                        std::string&) {
            injected_script->output_picker_calls.fetch_add(1, std::memory_order_relaxed);
            return std::optional<std::filesystem::path>(selected_output);
        };
        dependencies.sanitize = [injected_script](std::string_view input,
                                                   const HarPrivacySanitizerOptions& options,
                                                   std::stop_token cancellation)
            -> nudglet::OperationResult<HarPrivacySanitizerReport> {
            injected_script->sanitize_calls.fetch_add(1, std::memory_order_relaxed);
            injected_script->received_default_email_setting.store(options.redact_email_addresses,
                                                                   std::memory_order_relaxed);
            injected_script->received_default_telephone_setting.store(options.redact_telephone_numbers,
                                                                       std::memory_order_relaxed);
            const int mode = injected_script->sanitize_mode.load(std::memory_order_relaxed);
            if (mode == 1) {
                while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return OperationError{OperationErrorCode::cancelled, "scripted sanitizer cancellation"};
            }
            if (mode == 2) {
                return OperationError{OperationErrorCode::invalid_input, "scripted sanitizer failure"};
            }
            return sanitize_har_privacy(input, options, cancellation);
        };

        workspace = std::make_unique<HarPrivacySanitizerWorkspace>(tabs, std::move(dependencies));
        REQUIRE(tabs.children() == 1);
        page = dynamic_cast<Fl_Group*>(tabs.child(0));
        REQUIRE(page != nullptr);
    }

    void choose_and_sanitize() {
        auto* choose = find_widget<Fl_Button>(*page, "Choose HAR");
        auto* sanitize = find_widget<Fl_Button>(*page, "Sanitize selected HAR");
        REQUIRE(choose != nullptr);
        REQUIRE(sanitize != nullptr);
        choose->do_callback();
        REQUIRE(script->input_picker_calls.load(std::memory_order_relaxed) > 0);
        const int expected_calls = script->sanitize_calls.load(std::memory_order_relaxed) + 1;
        sanitize->do_callback();
        REQUIRE(pump_until([&] {
            return script->sanitize_calls.load(std::memory_order_relaxed) >= expected_calls && sanitize->active();
        }));
    }

    TemporaryDirectory directory;
    Fl_Tabs tabs;
    std::filesystem::path source_path;
    std::filesystem::path output_path;
    std::shared_ptr<Script> script;
    std::unique_ptr<HarPrivacySanitizerWorkspace> workspace;
    Fl_Group* page{};
};

[[nodiscard]] std::string read_bytes(const std::filesystem::path& path) {
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("could not open test output");
    return std::string(std::istreambuf_iterator<char>(input), std::istreambuf_iterator<char>());
}

} // namespace

TEST_CASE("HAR Privacy Sanitizer workspace defaults to privacy and verifies a new export") {
    HarWorkspaceHarness harness;
    auto* email = find_widget<Fl_Check_Button>(*harness.page, "Redact email addresses");
    auto* telephone = find_widget<Fl_Check_Button>(*harness.page, "Redact telephone numbers");
    auto* reveal = find_widget<Fl_Check_Button>(*harness.page, "Reveal original bytes");
    std::vector<Fl_Multiline_Input*> previews;
    collect_widgets(*harness.page, previews);
    REQUIRE(previews.size() == 3U); // before, after, and category summary
    auto* before = previews[0];
    auto* after = previews[1];
    auto* findings = find_widget<Fl_Hold_Browser>(*harness.page);
    auto* export_button = find_widget<Fl_Button>(*harness.page, "Export new sanitized HAR");
    REQUIRE(email != nullptr);
    REQUIRE(telephone != nullptr);
    REQUIRE(reveal != nullptr);
    REQUIRE(before != nullptr);
    REQUIRE(after != nullptr);
    REQUIRE(findings != nullptr);
    REQUIRE(export_button != nullptr);

    CHECK(email->value() == 1);
    CHECK(telephone->value() == 1);
    CHECK(reveal->value() == 0);
    harness.choose_and_sanitize();
    CHECK(harness.script->received_default_email_setting.load(std::memory_order_relaxed));
    CHECK(harness.script->received_default_telephone_setting.load(std::memory_order_relaxed));
    CHECK(findings->size() > 0);
    REQUIRE(before->value() != nullptr);
    CHECK(std::string_view(before->value()).find("Original preview is hidden") != std::string_view::npos);
    CHECK(std::string_view(before->value()).find("request-secret-value") == std::string_view::npos);
    REQUIRE(after->value() != nullptr);
    CHECK(std::string_view(after->value()).find("request-secret-value") == std::string_view::npos);
    CHECK(std::string_view(after->value()).find("[REDACTED]") != std::string_view::npos);
    REQUIRE(findings->text(1) != nullptr);
    CHECK(std::string_view(findings->text(1)).find("request-secret-value") == std::string_view::npos);

    reveal->value(1);
    reveal->do_callback();
    REQUIRE(before->value() != nullptr);
    CHECK(std::string_view(before->value()).find("request-secret-value") != std::string_view::npos);
    CHECK(export_button->active());

    export_button->do_callback();
    REQUIRE(pump_until([&] {
        return std::filesystem::exists(harness.output_path) && export_button->active();
    }));
    const std::string first_export = read_bytes(harness.output_path);
    CHECK(first_export.find("request-secret-value") == std::string::npos);
    CHECK(first_export.find("keep-this-debug-value") != std::string::npos);
    CHECK(read_bytes(harness.source_path) == kSampleHar);

    // Choosing the existing destination is rejected before publication; its contents survive.
    export_button->do_callback();
    CHECK(harness.script->output_picker_calls.load(std::memory_order_relaxed) == 2);
    CHECK(read_bytes(harness.output_path) == first_export);
}

TEST_CASE("HAR Privacy Sanitizer workspace withholds partial output after processing errors") {
    HarWorkspaceHarness harness;
    harness.script->sanitize_mode.store(2, std::memory_order_relaxed);
    harness.choose_and_sanitize();

    auto* export_button = find_widget<Fl_Button>(*harness.page, "Export new sanitized HAR");
    std::vector<Fl_Multiline_Input*> previews;
    collect_widgets(*harness.page, previews);
    REQUIRE(previews.size() == 3U);
    auto* after = previews[1];
    REQUIRE(export_button != nullptr);
    REQUIRE(after != nullptr);
    CHECK_FALSE(export_button->active());
    CHECK_FALSE(std::filesystem::exists(harness.output_path));
    REQUIRE(after->value() != nullptr);
    CHECK(std::string_view(after->value()).find("No sanitized output is available") != std::string_view::npos);
}

TEST_CASE("HAR Privacy Sanitizer workspace cancellation closes review and export") {
    HarWorkspaceHarness harness;
    harness.script->sanitize_mode.store(1, std::memory_order_relaxed);
    auto* choose = find_widget<Fl_Button>(*harness.page, "Choose HAR");
    auto* sanitize = find_widget<Fl_Button>(*harness.page, "Sanitize selected HAR");
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel");
    auto* export_button = find_widget<Fl_Button>(*harness.page, "Export new sanitized HAR");
    REQUIRE(choose != nullptr);
    REQUIRE(sanitize != nullptr);
    REQUIRE(cancel != nullptr);
    REQUIRE(export_button != nullptr);

    choose->do_callback();
    const int expected_calls = harness.script->sanitize_calls.load(std::memory_order_relaxed) + 1;
    sanitize->do_callback();
    REQUIRE(pump_until([&] {
        return harness.script->sanitize_calls.load(std::memory_order_relaxed) >= expected_calls && cancel->active();
    }));
    cancel->do_callback();
    REQUIRE(pump_until([&] { return sanitize->active() && !cancel->active(); }));
    CHECK_FALSE(export_button->active());
    CHECK_FALSE(std::filesystem::exists(harness.output_path));
}

