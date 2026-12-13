// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/redirect_chain_auditor_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Widget.H>
#include <FL/Fl_Window.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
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
using nudglet::OperationResult;
namespace redirects = nudglet::diagnostics;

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
            if (auto* match = find_widget_impl<Widget>(*nested, label, requested, seen); match != nullptr) {
                return match;
            }
        }
    }
    return nullptr;
}

template <typename Widget>
[[nodiscard]] Widget* find_widget(Fl_Group& group, std::string_view label = {}, std::size_t index = 0U) {
    std::size_t seen{};
    return find_widget_impl<Widget>(group, label, index, seen);
}

[[nodiscard]] bool label_contains(const Fl_Group& group, std::string_view expected) {
    for (int index = 0; index < group.children(); ++index) {
        const auto* child = group.child(index);
        if (child->label() != nullptr && std::string_view(child->label()).find(expected) != std::string_view::npos) {
            return true;
        }
        if (const auto* nested = dynamic_cast<const Fl_Group*>(child);
            nested != nullptr && label_contains(*nested, expected)) {
            return true;
        }
    }
    return false;
}

[[nodiscard]] Fl_Window* consent_window() {
    for (auto* window = Fl::first_window(); window != nullptr; window = Fl::next_window(window)) {
        if (window->label() != nullptr &&
            std::string_view(window->label()) == "Authorize one redirect audit") return window;
    }
    return nullptr;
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

[[nodiscard]] redirects::RedirectChainReport sample_report() {
    redirects::RedirectChainReport report;
    report.initial_url = "https://source.example/start?token=secret-token";
    report.final_url = "http://destination.example/final?key=secret-key";
    report.redirect_count = 1U;
    report.hostname_change_count = 1U;
    report.https_downgrade_count = 1U;
    report.stop_reason = redirects::RedirectChainStopReason::completed;
    report.hops.push_back({report.initial_url, 302,
                           "http://destination.example/final?key=secret-key", false, false});
    report.hops.push_back({report.final_url, 200, std::nullopt, true, true});
    return report;
}

[[nodiscard]] std::vector<redirects::RedirectChainReport> one_report() {
    std::vector<redirects::RedirectChainReport> reports;
    reports.push_back(sample_report());
    return reports;
}

[[nodiscard]] std::string_view input_value(const Fl_Multiline_Input* input) {
    return input == nullptr || input->value() == nullptr ? std::string_view{} : input->value();
}

TEST_CASE("Redirect chain workspace requires fresh consent and discloses exact targets and redirect hosts") {
    constexpr std::string_view target = "https://source.example/private/path?token=visible-only-in-consent";
    std::atomic<std::size_t> calls{};
    std::atomic<bool> options_were_safe{};
    std::atomic<bool> exact_target_was_forwarded{};
    nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
    services.audit = [&](const std::vector<std::string>& urls, const redirects::RedirectChainOptions& options,
                         std::stop_token) -> OperationResult<std::vector<redirects::RedirectChainReport>> {
        exact_target_was_forwarded.store(urls.size() == 1U && urls.front() == target,
                                         std::memory_order_relaxed);
        options_were_safe.store(options.user_confirmed_network_access &&
                                    options.maximum_targets == redirects::kRedirectChainAuditorMaximumTargets &&
                                    options.maximum_redirects == 5U &&
                                    options.maximum_duration == std::chrono::seconds(10),
                                std::memory_order_relaxed);
        calls.fetch_add(1U, std::memory_order_release);
        return one_report();
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
    auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
    auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
    REQUIRE(targets != nullptr);
    REQUIRE(review != nullptr);

    targets->value(std::string(target).c_str());
    review->do_callback();
    CHECK(calls.load(std::memory_order_acquire) == 0U);

    auto* dialog = consent_window();
    REQUIRE(dialog != nullptr);
    auto* reviewed_targets = find_widget<Fl_Multiline_Input>(*dialog, {}, 0U);
    auto* disclosure = find_widget<Fl_Multiline_Input>(*dialog, {}, 1U);
    auto* consent = find_widget<Fl_Check_Button>(*dialog);
    auto* confirm = find_widget<Fl_Button>(*dialog, "Consent and start this run");
    REQUIRE(reviewed_targets != nullptr);
    REQUIRE(disclosure != nullptr);
    REQUIRE(consent != nullptr);
    REQUIRE(confirm != nullptr);
    CHECK(input_value(reviewed_targets).find(target) != std::string_view::npos);
    CHECK(input_value(disclosure).find("additional hosts named by redirects") != std::string_view::npos);
    CHECK(input_value(disclosure).find("path and query") != std::string_view::npos);
    CHECK_FALSE(confirm->active());

    consent->value(1);
    consent->do_callback();
    REQUIRE(confirm->active());
    confirm->do_callback();
    REQUIRE(pump_until([&] { return calls.load(std::memory_order_acquire) == 1U; }));
    CHECK(exact_target_was_forwarded.load(std::memory_order_relaxed));
    CHECK(options_were_safe.load(std::memory_order_relaxed));
}

TEST_CASE("Redirect chain workspace cancellation of the consent dialog makes no request") {
    std::atomic<std::size_t> calls{};
    nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
    services.audit = [&](const std::vector<std::string>&, const redirects::RedirectChainOptions&,
                         std::stop_token) -> OperationResult<std::vector<redirects::RedirectChainReport>> {
        calls.fetch_add(1U, std::memory_order_release);
        return one_report();
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
    auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
    auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
    REQUIRE(targets != nullptr);
    REQUIRE(review != nullptr);
    targets->value("https://consent.example/");
    review->do_callback();

    auto* dialog = consent_window();
    REQUIRE(dialog != nullptr);
    auto* cancel = find_widget<Fl_Button>(*dialog, "Cancel; do not make requests");
    REQUIRE(cancel != nullptr);
    cancel->do_callback();
    CHECK(calls.load(std::memory_order_acquire) == 0U);

    review->do_callback();
    dialog = consent_window();
    REQUIRE(dialog != nullptr);
    auto* consent = find_widget<Fl_Check_Button>(*dialog);
    auto* confirm = find_widget<Fl_Button>(*dialog, "Consent and start this run");
    REQUIRE(consent != nullptr);
    REQUIRE(confirm != nullptr);
    CHECK_FALSE(confirm->active());
    CHECK(calls.load(std::memory_order_acquire) == 0U);
}

TEST_CASE("Redirect chain workspace rejects oversized target batches before opening consent") {
    std::atomic<std::size_t> calls{};
    nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
    services.audit = [&](const std::vector<std::string>&, const redirects::RedirectChainOptions&,
                         std::stop_token) -> OperationResult<std::vector<redirects::RedirectChainReport>> {
        calls.fetch_add(1U, std::memory_order_release);
        return one_report();
    };
    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
    auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
    auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
    REQUIRE(targets != nullptr);
    REQUIRE(review != nullptr);

    std::string oversized_batch;
    for (std::size_t index = 0U; index <= redirects::kRedirectChainAuditorMaximumTargets; ++index) {
        if (!oversized_batch.empty()) oversized_batch.push_back('\n');
        oversized_batch.append("https://target").append(std::to_string(index)).append(".example/");
    }
    targets->value(oversized_batch.c_str());
    review->do_callback();

    CHECK(consent_window() == nullptr);
    CHECK(calls.load(std::memory_order_acquire) == 0U);
}

TEST_CASE("Redirect chain workspace enforces individual and aggregate URL byte limits") {
    const auto reject_before_consent = [](std::string input, std::string_view expected_message) {
        std::atomic<std::size_t> calls{};
        nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
        services.audit = [&](const std::vector<std::string>&, const redirects::RedirectChainOptions&,
                             std::stop_token) -> OperationResult<std::vector<redirects::RedirectChainReport>> {
            calls.fetch_add(1U, std::memory_order_release);
            return one_report();
        };
        Fl_Tabs parent_tabs(0, 0, 1200, 850);
        nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
        auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
        auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
        REQUIRE(targets != nullptr);
        REQUIRE(review != nullptr);
        targets->value(input.c_str());
        review->do_callback();
        CHECK(consent_window() == nullptr);
        CHECK(label_contains(parent_tabs, expected_message));
        CHECK(calls.load(std::memory_order_acquire) == 0U);
    };

    reject_before_consent("https://long.example/" +
                              std::string(redirects::kRedirectChainAuditorMaximumUrlBytes, 'x'),
                          "Each URL is limited to 8 KiB.");

    constexpr std::size_t target_bytes = 6'554U;
    constexpr std::string_view prefix = "https://aggregate.example/";
    std::string aggregate;
    for (std::size_t index = 0U; index < 10U; ++index) {
        if (!aggregate.empty()) aggregate.push_back('\n');
        aggregate.append(prefix).append(target_bytes - prefix.size(), 'x');
    }
    REQUIRE(aggregate.size() <= redirects::kRedirectChainAuditorMaximumTotalTargetBytes +
                                      redirects::kRedirectChainAuditorMaximumTargets);
    reject_before_consent(std::move(aggregate), "All URL targets together are limited to 64 KiB.");
}

TEST_CASE("Redirect chain workspace hides URL identities until explicit reveal and sanitizes report text") {
    nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
    services.audit = [](const std::vector<std::string>&, const redirects::RedirectChainOptions&,
                        std::stop_token) -> OperationResult<std::vector<redirects::RedirectChainReport>> {
        auto report = sample_report();
        report.explanation = "private explanation\nwith a control character";
        return std::vector<redirects::RedirectChainReport>{std::move(report)};
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
    auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
    auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
    REQUIRE(targets != nullptr);
    REQUIRE(review != nullptr);
    targets->value("https://source.example/private/path?token=secret-token");
    review->do_callback();
    auto* dialog = consent_window();
    REQUIRE(dialog != nullptr);
    auto* consent = find_widget<Fl_Check_Button>(*dialog);
    auto* confirm = find_widget<Fl_Button>(*dialog, "Consent and start this run");
    REQUIRE(consent != nullptr);
    REQUIRE(confirm != nullptr);
    consent->value(1);
    consent->do_callback();
    confirm->do_callback();

    auto* entries = find_widget<Fl_Browser>(parent_tabs);
    auto* reveal = find_widget<Fl_Check_Button>(parent_tabs,
        "Reveal URL identities in the report (hosts, paths, and query values may be sensitive)");
    auto* detail = find_widget<Fl_Multiline_Input>(parent_tabs, {}, 2U);
    REQUIRE(entries != nullptr);
    REQUIRE(reveal != nullptr);
    REQUIRE(detail != nullptr);
    REQUIRE(pump_until([&] { return entries->size() == 3; }));

    const std::string first_row(entries->text(1));
    CHECK(first_row.find("secret-token") == std::string::npos);
    CHECK(first_row.find("source.example") == std::string::npos);
    CHECK(input_value(detail).find("secret-token") == std::string_view::npos);
    CHECK(input_value(detail).find("URL hidden") != std::string_view::npos);
    CHECK(input_value(detail).find("private explanation with a control character") != std::string_view::npos);

    reveal->value(1);
    reveal->do_callback();
    CHECK(std::string_view(entries->text(1)).find("source.example") != std::string_view::npos);
    CHECK(input_value(detail).find("secret-token") != std::string_view::npos);
}

TEST_CASE("Redirect chain workspace discards partial results after cancellation") {
    std::atomic<bool> runner_started{};
    std::atomic<bool> runner_cancelled{};
    nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
    services.audit = [&](const std::vector<std::string>&, const redirects::RedirectChainOptions&,
                         std::stop_token cancellation)
        -> OperationResult<std::vector<redirects::RedirectChainReport>> {
        runner_started.store(true, std::memory_order_release);
        while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
        runner_cancelled.store(true, std::memory_order_release);
        return one_report();
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
    auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
    auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
    REQUIRE(targets != nullptr);
    REQUIRE(review != nullptr);
    targets->value("https://cancel.example/?private=yes");
    review->do_callback();
    auto* dialog = consent_window();
    REQUIRE(dialog != nullptr);
    auto* consent = find_widget<Fl_Check_Button>(*dialog);
    auto* confirm = find_widget<Fl_Button>(*dialog, "Consent and start this run");
    REQUIRE(consent != nullptr);
    REQUIRE(confirm != nullptr);
    consent->value(1);
    consent->do_callback();
    confirm->do_callback();

    auto* cancel = find_widget<Fl_Button>(parent_tabs, "Cancel run");
    auto* entries = find_widget<Fl_Browser>(parent_tabs);
    auto* summary = find_widget<Fl_Multiline_Input>(parent_tabs, {}, 1U);
    REQUIRE(cancel != nullptr);
    REQUIRE(entries != nullptr);
    REQUIRE(summary != nullptr);
    REQUIRE(pump_until([&] { return runner_started.load(std::memory_order_acquire) && cancel->active(); }));
    cancel->do_callback();
    REQUIRE(pump_until([&] {
        return runner_cancelled.load(std::memory_order_acquire) &&
               std::string_view(summary->value()).find("No partial report is retained") != std::string_view::npos;
    }));
    CHECK(entries->size() == 0);
    CHECK(std::string_view(summary->value()).find("private=yes") == std::string_view::npos);
}

TEST_CASE("Redirect chain workspace maps injected failures to privacy-safe generic errors") {
    constexpr std::string_view secret = "private/path?token=do-not-display";
    nudglet::desktop::RedirectChainAuditorWorkspaceServices services;
    services.audit = [](const std::vector<std::string>&, const redirects::RedirectChainOptions&,
                        std::stop_token) -> OperationResult<std::vector<redirects::RedirectChainReport>> {
        return OperationError{OperationErrorCode::io_error,
                              "Sensitive transport details: private/path?token=do-not-display"};
    };

    Fl_Tabs parent_tabs(0, 0, 1200, 850);
    nudglet::desktop::RedirectChainAuditorWorkspace workspace(parent_tabs, std::move(services));
    auto* targets = find_widget<Fl_Multiline_Input>(parent_tabs);
    auto* review = find_widget<Fl_Button>(parent_tabs, "Review and authorize");
    REQUIRE(targets != nullptr);
    REQUIRE(review != nullptr);
    targets->value("https://error.example/");
    review->do_callback();
    auto* dialog = consent_window();
    REQUIRE(dialog != nullptr);
    auto* consent = find_widget<Fl_Check_Button>(*dialog);
    auto* confirm = find_widget<Fl_Button>(*dialog, "Consent and start this run");
    REQUIRE(consent != nullptr);
    REQUIRE(confirm != nullptr);
    consent->value(1);
    consent->do_callback();
    confirm->do_callback();

    auto* summary = find_widget<Fl_Multiline_Input>(parent_tabs, {}, 1U);
    REQUIRE(summary != nullptr);
    REQUIRE(pump_until([&] {
        return std::string_view(summary->value()).find("No report was produced.") != std::string_view::npos;
    }));
    CHECK(std::string_view(summary->value()).find(secret) == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("Sensitive transport") == std::string_view::npos);
}

} // namespace
