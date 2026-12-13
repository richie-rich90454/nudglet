// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/dns_tls_diagnoser_workspace.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Browser.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Tabs.H>
#include <FL/Fl_Window.H>
#include <FL/Fl_Widget.H>

#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::diagnostics::DnsQueryReport;
using nudglet::diagnostics::DnsQueryStatus;
using nudglet::diagnostics::DnsRecordAnswer;
using nudglet::diagnostics::DnsRecordType;
using nudglet::diagnostics::DnsTlsCertificate;
using nudglet::diagnostics::DnsTlsConnectionStatus;
using nudglet::diagnostics::DnsTlsDiagnoserOptions;
using nudglet::diagnostics::DnsTlsDiagnoserReport;
using nudglet::desktop::DnsTlsDiagnoserWorkspace;
using nudglet::desktop::DnsTlsDiagnoserWorkspaceDependencies;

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

[[nodiscard]] Fl_Window* consent_window() {
    for (auto* window = Fl::first_window(); window != nullptr; window = Fl::next_window(window)) {
        const char* label = window->label();
        if (label != nullptr && std::string_view(label) == "Authorize one DNS and TLS run") return window;
    }
    return nullptr;
}

[[nodiscard]] DnsTlsDiagnoserReport fixture_report(std::string_view hostname) {
    DnsTlsDiagnoserReport report;
    report.hostname = std::string(hostname);

    DnsQueryReport address_query;
    address_query.type = DnsRecordType::a;
    address_query.status = DnsQueryStatus::success;
    address_query.answers.push_back(DnsRecordAnswer{"203.0.113.14", 120U, 0U});
    report.dns_queries.push_back(std::move(address_query));

    DnsQueryReport text_query;
    text_query.type = DnsRecordType::txt;
    text_query.status = DnsQueryStatus::success;
    text_query.answers.push_back(DnsRecordAnswer{"verification-secret-92817", 60U, 0U});
    report.dns_queries.push_back(std::move(text_query));

    report.tls.status = DnsTlsConnectionStatus::connected;
    report.tls.tls_version = "TLSv1.3";
    report.tls.cipher = "TLS_AES_128_GCM_SHA256";
    report.tls.certificate_chain_trusted = true;
    report.tls.hostname_matches = true;
    DnsTlsCertificate certificate;
    certificate.subject = "CN=private-subject.example.test, emailAddress=owner@example.test";
    certificate.issuer = "CN=private-test-issuer";
    certificate.not_before_utc = "2026-01-01T00:00:00Z";
    certificate.not_after_utc = "2027-01-01T00:00:00Z";
    certificate.sha256_fingerprint = "sha256-private-fingerprint-1234";
    certificate.subject_alternative_names.push_back("private-san.example.test");
    report.tls.certificate_chain.push_back(std::move(certificate));
    return report;
}

struct Script final {
    // 0 returns a deterministic report, 1 waits for cancellation, and 2 returns an error.
    std::atomic<int> mode{};
    std::atomic<int> calls{};
    std::atomic<int> options_confirmed{};
    std::atomic<int> maximum_duration_seconds{};
    std::atomic<int> maximum_tls_addresses{};
    std::mutex mutex;
    std::string last_hostname;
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

class DnsTlsWorkspaceHarness final {
public:
    explicit DnsTlsWorkspaceHarness() : tabs(0, 0, 1200, 900), script(std::make_shared<Script>()) {
        DnsTlsDiagnoserWorkspaceDependencies dependencies;
        const auto injected_script = script;
        dependencies.diagnose = [injected_script](std::string_view hostname,
                                                  const DnsTlsDiagnoserOptions& options,
                                                  std::stop_token cancellation)
            -> nudglet::OperationResult<DnsTlsDiagnoserReport> {
            {
                std::lock_guard lock(injected_script->mutex);
                injected_script->last_hostname.assign(hostname);
            }
            injected_script->options_confirmed.store(options.user_confirmed_network_access ? 1 : 0,
                                                      std::memory_order_relaxed);
            injected_script->maximum_duration_seconds.store(
                static_cast<int>(std::chrono::duration_cast<std::chrono::seconds>(options.maximum_duration).count()),
                std::memory_order_relaxed);
            injected_script->maximum_tls_addresses.store(static_cast<int>(options.maximum_tls_addresses),
                                                          std::memory_order_relaxed);
            injected_script->calls.fetch_add(1, std::memory_order_release);
            const int mode = injected_script->mode.load(std::memory_order_relaxed);
            if (mode == 1) {
                while (!cancellation.stop_requested()) std::this_thread::sleep_for(std::chrono::milliseconds(1));
                return OperationError{OperationErrorCode::cancelled, "scripted DNS/TLS cancellation"};
            }
            if (mode == 2) {
                return OperationError{OperationErrorCode::io_error, "scripted resolver failure containing private detail"};
            }
            return fixture_report(hostname);
        };
        workspace = std::make_unique<DnsTlsDiagnoserWorkspace>(tabs, std::move(dependencies));
        REQUIRE(tabs.children() == 1);
        page = dynamic_cast<Fl_Group*>(tabs.child(0));
        REQUIRE(page != nullptr);
    }

    [[nodiscard]] Fl_Input* hostname_input() const {
        return find_widget<Fl_Input>(*page);
    }

    void open_consent(std::string hostname = "Diagnostics.Example.Test") {
        auto* input = hostname_input();
        auto* review = find_widget<Fl_Button>(*page, "Review disclosure & authorize");
        REQUIRE(input != nullptr);
        REQUIRE(review != nullptr);
        input->value(hostname.c_str());
        review->do_callback();
        REQUIRE(consent_window() != nullptr);
    }

    void authorize_current_run() {
        auto* consent = consent_window();
        REQUIRE(consent != nullptr);
        auto* agree = find_widget<Fl_Check_Button>(*consent, "I understand and authorize");
        auto* confirm = find_widget<Fl_Button>(*consent, "Consent and start this run");
        REQUIRE(agree != nullptr);
        REQUIRE(confirm != nullptr);
        agree->value(1);
        agree->do_callback();
        REQUIRE(confirm->active());
        confirm->do_callback();
    }

    void wait_until_run_finishes() {
        auto* cancel = find_widget<Fl_Button>(*page, "Cancel active run");
        REQUIRE(cancel != nullptr);
        REQUIRE(pump_until([&] { return script->calls.load(std::memory_order_acquire) > 0 && !cancel->active(); }));
    }

    Fl_Tabs tabs;
    std::shared_ptr<Script> script;
    std::unique_ptr<DnsTlsDiagnoserWorkspace> workspace;
    Fl_Group* page{};
};

} // namespace

TEST_CASE("DNS and TLS workspace requires one-run consent and redacts report values by default") {
    DnsTlsWorkspaceHarness harness;
    std::vector<Fl_Choice*> choices;
    collect_widgets(*harness.page, choices);
    REQUIRE(choices.size() == 2U);
    choices[0]->value(2); // 20 seconds
    choices[1]->value(3); // 4 public TLS addresses

    harness.open_consent("Diagnostics.Example.Test");
    auto* consent = consent_window();
    REQUIRE(consent != nullptr);
    auto* disclosed_hostname = find_widget<Fl_Input>(*consent);
    auto* disclosure = find_widget<Fl_Multiline_Input>(*consent);
    auto* agree = find_widget<Fl_Check_Button>(*consent, "I understand and authorize");
    auto* confirm = find_widget<Fl_Button>(*consent, "Consent and start this run");
    auto* decline = find_widget<Fl_Button>(*consent, "Cancel; do not run");
    REQUIRE(disclosed_hostname != nullptr);
    REQUIRE(disclosure != nullptr);
    REQUIRE(agree != nullptr);
    REQUIRE(confirm != nullptr);
    REQUIRE(decline != nullptr);
    REQUIRE(disclosed_hostname->value() != nullptr);
    CHECK(std::string_view(disclosed_hostname->value()) == "Diagnostics.Example.Test");
    REQUIRE(disclosure->value() != nullptr);
    const std::string_view exact_disclosure(disclosure->value());
    CHECK(exact_disclosure.find("Diagnostics.Example.Test") != std::string_view::npos);
    CHECK(exact_disclosure.find("A, AAAA, CNAME, MX, and TXT") != std::string_view::npos);
    CHECK(exact_disclosure.find("4 pinned address(es)") != std::string_view::npos);
    CHECK(exact_disclosure.find("20 seconds") != std::string_view::npos);
    CHECK(exact_disclosure.find("TLS SNI") != std::string_view::npos);
    CHECK(exact_disclosure.find("No HTTP request or application data is sent") != std::string_view::npos);
    CHECK(exact_disclosure.find("single run") != std::string_view::npos);
    CHECK(agree->value() == 0);
    CHECK_FALSE(confirm->active());
    CHECK(harness.script->calls.load(std::memory_order_acquire) == 0);
    decline->do_callback();
    CHECK(harness.script->calls.load(std::memory_order_acquire) == 0);

    // A new consent dialog requires a fresh affirmative action before the injected diagnoser runs.
    harness.open_consent("Diagnostics.Example.Test");
    harness.authorize_current_run();
    harness.wait_until_run_finishes();
    CHECK(harness.script->calls.load(std::memory_order_acquire) == 1);
    CHECK(harness.script->options_confirmed.load(std::memory_order_relaxed) == 1);
    CHECK(harness.script->maximum_duration_seconds.load(std::memory_order_relaxed) == 20);
    CHECK(harness.script->maximum_tls_addresses.load(std::memory_order_relaxed) == 4);
    {
        std::lock_guard lock(harness.script->mutex);
        CHECK(harness.script->last_hostname == "Diagnostics.Example.Test");
    }

    auto* summary = find_widget<Fl_Multiline_Input>(*harness.page);
    auto* entries = find_widget<Fl_Hold_Browser>(*harness.page);
    auto* reveal = find_widget<Fl_Check_Button>(*harness.page, "Reveal DNS answer");
    auto* clear = find_widget<Fl_Button>(*harness.page, "Clear hostname and report");
    std::vector<Fl_Multiline_Input*> text_fields;
    collect_widgets(*harness.page, text_fields);
    REQUIRE(text_fields.size() == 3U); // Scope, summary, and selected-entry details.
    summary = text_fields[1];
    auto* detail = text_fields[2];
    REQUIRE(summary != nullptr);
    REQUIRE(entries != nullptr);
    REQUIRE(reveal != nullptr);
    REQUIRE(clear != nullptr);
    REQUIRE(detail != nullptr);
    CHECK(reveal->value() == 0);
    REQUIRE(summary->value() != nullptr);
    CHECK(std::string_view(summary->value()).find("203.0.113.14") == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("verification-secret-92817") == std::string_view::npos);
    CHECK(std::string_view(summary->value()).find("private-subject.example.test") == std::string_view::npos);
    CHECK(entries->size() == 6);

    entries->value(2); // First A answer.
    entries->do_callback();
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("Value: hidden") != std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("203.0.113.14") == std::string_view::npos);
    reveal->value(1);
    reveal->do_callback();
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("203.0.113.14") != std::string_view::npos);

    entries->value(4); // TXT answer can contain email, token, and verification values.
    entries->do_callback();
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("verification-secret-92817") != std::string_view::npos);
    entries->value(5); // Certificate identity.
    entries->do_callback();
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("private-subject.example.test") != std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("sha256-private-fingerprint-1234") != std::string_view::npos);
    entries->value(6); // Subject alternative name.
    entries->do_callback();
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("private-san.example.test") != std::string_view::npos);

    reveal->value(0);
    reveal->do_callback();
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("Name: hidden") != std::string_view::npos);
    CHECK(std::string_view(detail->value()).find("private-san.example.test") == std::string_view::npos);

    clear->do_callback();
    CHECK(harness.hostname_input()->value()[0] == '\0');
    CHECK(entries->size() == 0);
    CHECK(reveal->value() == 0);
    REQUIRE(detail->value() != nullptr);
    CHECK(std::string_view(detail->value()).find("Sensitive DNS answer") != std::string_view::npos);
}

TEST_CASE("DNS and TLS workspace suppresses partial data after resolver failures") {
    DnsTlsWorkspaceHarness harness;
    harness.script->mode.store(2, std::memory_order_relaxed);
    harness.open_consent("failure.example.test");
    harness.authorize_current_run();
    harness.wait_until_run_finishes();

    auto* entries = find_widget<Fl_Hold_Browser>(*harness.page);
    auto* reveal = find_widget<Fl_Check_Button>(*harness.page, "Reveal DNS answer");
    std::vector<Fl_Multiline_Input*> text_fields;
    collect_widgets(*harness.page, text_fields);
    REQUIRE(text_fields.size() == 3U);
    REQUIRE(entries != nullptr);
    REQUIRE(reveal != nullptr);
    CHECK(entries->size() == 0);
    CHECK(reveal->value() == 0);
    REQUIRE(text_fields[1]->value() != nullptr);
    CHECK(std::string_view(text_fields[1]->value()).find("could not produce a report") != std::string_view::npos);
    REQUIRE(text_fields[2]->value() != nullptr);
    CHECK(std::string_view(text_fields[2]->value()).find("No report is available") != std::string_view::npos);
    CHECK(std::string_view(text_fields[1]->value()).find("private detail") == std::string_view::npos);
    CHECK(std::string_view(text_fields[2]->value()).find("failure.example.test") == std::string_view::npos);
}

TEST_CASE("DNS and TLS workspace cancellation discards the in-flight report") {
    DnsTlsWorkspaceHarness harness;
    harness.script->mode.store(1, std::memory_order_relaxed);
    harness.open_consent("cancel.example.test");
    harness.authorize_current_run();
    auto* cancel = find_widget<Fl_Button>(*harness.page, "Cancel active run");
    auto* entries = find_widget<Fl_Hold_Browser>(*harness.page);
    REQUIRE(cancel != nullptr);
    REQUIRE(entries != nullptr);
    REQUIRE(pump_until([&] { return harness.script->calls.load(std::memory_order_acquire) == 1 && cancel->active(); }));
    cancel->do_callback();
    REQUIRE(pump_until([&] { return !cancel->active(); }));
    CHECK(entries->size() == 0);
    std::vector<Fl_Multiline_Input*> text_fields;
    collect_widgets(*harness.page, text_fields);
    REQUIRE(text_fields.size() == 3U);
    REQUIRE(text_fields[1]->value() != nullptr);
    CHECK(std::string_view(text_fields[1]->value()).find("cancelled") != std::string_view::npos);
    CHECK(std::string_view(text_fields[1]->value()).find("cancel.example.test") == std::string_view::npos);
}

