// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/broken_link_checker.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::BrokenLinkCheckerInput;
using nudglet::diagnostics::BrokenLinkCheckerOptions;
using nudglet::diagnostics::BrokenLinkCheckerReport;
using nudglet::diagnostics::BrokenLinkFinding;
using nudglet::diagnostics::BrokenLinkStatus;
using nudglet::diagnostics::check_broken_links;
using nudglet::diagnostics::check_broken_links_with_fetcher;
using nudglet::diagnostics::RedirectChainNetworkFailure;
using nudglet::diagnostics::RedirectHopFetcher;
using nudglet::diagnostics::RedirectHopResponse;

class TemporaryTree {
  public:
    TemporaryTree() {
        static std::atomic<unsigned long long> next_id{0U};
        const auto nonce = std::chrono::steady_clock::now().time_since_epoch().count();
        root_ = std::filesystem::temp_directory_path() /
                ("nudglet-broken-link-checker-" + std::to_string(nonce) + "-" +
                 std::to_string(next_id.fetch_add(1U, std::memory_order_relaxed)));
        std::filesystem::create_directories(root_);
    }

    ~TemporaryTree() {
        std::error_code error;
        std::filesystem::remove_all(root_, error);
    }

    TemporaryTree(const TemporaryTree&) = delete;
    TemporaryTree& operator=(const TemporaryTree&) = delete;

    [[nodiscard]] const std::filesystem::path& root() const noexcept { return root_; }

    void write(std::string_view relative_path, std::string_view contents) const {
        const auto path = root_ / std::filesystem::path(std::string(relative_path));
        std::filesystem::create_directories(path.parent_path());
        std::ofstream stream(path, std::ios::binary);
        REQUIRE(stream.good());
        stream.write(contents.data(), static_cast<std::streamsize>(contents.size()));
        REQUIRE(stream.good());
    }

  private:
    std::filesystem::path root_;
};

template <typename T> T value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

[[nodiscard]] const BrokenLinkFinding& finding_for(const BrokenLinkCheckerReport& report,
                                                   std::string_view target) {
    const auto found = std::find_if(report.findings.begin(), report.findings.end(),
                                    [target](const auto& finding) { return finding.target == target; });
    REQUIRE(found != report.findings.end());
    return *found;
}

} // namespace

TEST_CASE("Broken Link Checker scans local Markdown and HTML files offline") {
    TemporaryTree tree;
    tree.write("docs/index.md",
               "# Links\n[existing](assets/picture%20one.png) [missing](missing.md)\n"
               "`[inline code](ignored.md)`\n\n```html\n<a href=\"fenced.md\">example</a>\n```\n"
               "[reference][guide]\n[guide]: https://docs.example.test/guide\n");
    tree.write("docs/assets/picture one.png", "fixture");
    tree.write("docs/assets/small.png", "fixture");
    tree.write("docs/assets/large.png", "fixture");
    tree.write("docs/page.html",
               "<a href=\"index.md#links\">home</a><img src='missing.png' "
               "srcset='assets/small.png 1x, assets/large.png 2x'>"
               "<!-- <a href='comment.md'> --><script>const s=\"<a href='script.md'>\";</script>");

    BrokenLinkCheckerInput input;
    input.selected_paths = {tree.root() / "docs/index.md", tree.root() / "docs"};
    const auto result = check_broken_links(input);
    const auto report = value_of(result);

    CHECK(report.files_scanned == 2U);
    CHECK(report.links_found == 7U);
    CHECK(report.unique_remote_urls_checked == 0U);
    CHECK(finding_for(report, "assets/picture%20one.png").status == BrokenLinkStatus::local_target);
    CHECK(finding_for(report, "missing.md").status == BrokenLinkStatus::missing_local_target);
    CHECK(finding_for(report, "missing.png").status == BrokenLinkStatus::missing_local_target);
    CHECK(finding_for(report, "index.md#links").status == BrokenLinkStatus::local_target);
    CHECK(finding_for(report, "assets/small.png").status == BrokenLinkStatus::local_target);
    CHECK(finding_for(report, "assets/large.png").status == BrokenLinkStatus::local_target);
    CHECK(finding_for(report, "https://docs.example.test/guide").status ==
          BrokenLinkStatus::network_not_authorized);
    CHECK(report.findings.end() ==
          std::find_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.target == "ignored.md" || finding.target == "fenced.md" ||
                     finding.target == "comment.md" || finding.target == "script.md";
          }));
}

TEST_CASE("Broken Link Checker requires consent before public checks and deduplicates URLs") {
    BrokenLinkCheckerInput input;
    input.supplied_urls = {"https://docs.example.com/ok", "https://docs.example.com/ok"};
    std::size_t calls = 0U;
    const RedirectHopFetcher fetcher = [&calls](std::string_view,
                                                std::stop_token) -> OperationResult<RedirectHopResponse> {
        ++calls;
        return RedirectHopResponse{200, std::nullopt};
    };

    const auto offline_result = check_broken_links_with_fetcher(input, fetcher);
    const auto offline = value_of(offline_result);
    CHECK(calls == 0U);
    REQUIRE(offline.findings.size() == 2U);
    CHECK(offline.findings[0].status == BrokenLinkStatus::network_not_authorized);
    CHECK(offline.findings[1].status == BrokenLinkStatus::network_not_authorized);

    BrokenLinkCheckerOptions options;
    options.user_confirmed_network_access = true;
    const auto online_result = check_broken_links_with_fetcher(input, fetcher, options);
    const auto online = value_of(online_result);
    CHECK(calls == 1U);
    CHECK(online.unique_remote_urls_checked == 1U);
    CHECK(online.findings[0].status == BrokenLinkStatus::valid);
    CHECK(online.findings[1].status == BrokenLinkStatus::valid);
}

TEST_CASE(
    "Broken Link Checker distinguishes redirects, dead links, auth, temporary errors, DNS, and timeouts") {
    BrokenLinkCheckerInput input;
    input.supplied_urls = {
        "https://links.example.com/good",
        "https://links.example.com/redirect",
        "https://links.example.com/dead",
        "https://links.example.com/auth",
        "https://links.example.com/temporary",
        "https://links.example.com/dns",
        "https://links.example.com/timeout",
        "https://links.example.com/tls",
        "https://links.example.com/connection",
        "https://links.example.com/response-limit",
        "https://links.example.com/transport",
        "https://127.0.0.1/private",
        "https://bad host",
    };
    std::vector<std::string> visited;
    const RedirectHopFetcher fetcher = [&visited](std::string_view url,
                                                  std::stop_token) -> OperationResult<RedirectHopResponse> {
        visited.emplace_back(url);
        if (url.ends_with("/redirect")) {
            return RedirectHopResponse{302, "/landing"};
        }
        if (url.ends_with("/landing") || url.ends_with("/good")) {
            return RedirectHopResponse{200, std::nullopt};
        }
        if (url.ends_with("/dead")) {
            return RedirectHopResponse{404, std::nullopt};
        }
        if (url.ends_with("/auth")) {
            return RedirectHopResponse{401, std::nullopt};
        }
        if (url.ends_with("/temporary")) {
            return RedirectHopResponse{503, std::nullopt};
        }
        if (url.ends_with("/dns")) {
            return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::dns_resolution};
        }
        if (url.ends_with("/timeout")) {
            return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::timeout};
        }
        if (url.ends_with("/tls")) {
            return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::tls};
        }
        if (url.ends_with("/connection")) {
            return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::connection};
        }
        if (url.ends_with("/response-limit")) {
            return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::response_limit};
        }
        if (url.ends_with("/transport")) {
            return RedirectHopResponse{0, std::nullopt, RedirectChainNetworkFailure::transport};
        }
        return OperationError{OperationErrorCode::internal_error,
                              "Unexpected request in deterministic fixture."};
    };
    BrokenLinkCheckerOptions options;
    options.user_confirmed_network_access = true;

    const auto result = check_broken_links_with_fetcher(input, fetcher, options);
    const auto report = value_of(result);

    CHECK(finding_for(report, "https://links.example.com/good").status == BrokenLinkStatus::valid);
    CHECK(finding_for(report, "https://links.example.com/redirect").status == BrokenLinkStatus::redirected);
    CHECK(finding_for(report, "https://links.example.com/redirect").redirect_count == 1U);
    CHECK(finding_for(report, "https://links.example.com/dead").status == BrokenLinkStatus::dead);
    CHECK(finding_for(report, "https://links.example.com/auth").status ==
          BrokenLinkStatus::authentication_required);
    CHECK(finding_for(report, "https://links.example.com/temporary").status ==
          BrokenLinkStatus::temporary_error);
    CHECK(finding_for(report, "https://links.example.com/dns").status == BrokenLinkStatus::dns_failure);
    CHECK(finding_for(report, "https://links.example.com/timeout").status == BrokenLinkStatus::timeout);
    CHECK(finding_for(report, "https://links.example.com/tls").status == BrokenLinkStatus::network_failure);
    CHECK(finding_for(report, "https://links.example.com/connection").status ==
          BrokenLinkStatus::temporary_error);
    CHECK(finding_for(report, "https://links.example.com/response-limit").status ==
          BrokenLinkStatus::network_failure);
    CHECK(finding_for(report, "https://links.example.com/transport").status ==
          BrokenLinkStatus::network_failure);
    CHECK(finding_for(report, "https://127.0.0.1/private").status == BrokenLinkStatus::blocked_address);
    CHECK(finding_for(report, "https://bad host").status == BrokenLinkStatus::malformed_url);
    CHECK(std::find_if(visited.begin(), visited.end(), [](const auto& url) {
              return url.find("127.0.0.1") != std::string::npos;
          }) == visited.end());
}

TEST_CASE("Broken Link Checker bounds project traversal and propagates cancellation") {
    TemporaryTree tree;
    tree.write("a.md", "[one](one.txt)\n[two](two.txt)\n");

    BrokenLinkCheckerInput input;
    input.selected_paths = {tree.root()};
    BrokenLinkCheckerOptions limited;
    limited.maximum_links = 1U;
    const auto limited_result = check_broken_links(input, limited);
    const auto report = value_of(limited_result);
    CHECK(report.links_found == 1U);
    CHECK(report.links_truncated);
    CHECK(report.findings.size() == 1U);

    std::stop_source stop_source;
    stop_source.request_stop();
    const auto cancelled_result = check_broken_links(input, {}, stop_source.get_token());
    const auto error = error_of(cancelled_result);
    CHECK(error.code == OperationErrorCode::cancelled);
}

TEST_CASE("Broken Link Checker bounds selected files, directory entries, input bytes, and remote URLs") {
    TemporaryTree tree;
    tree.write("a.md", "[first](first.txt)\n");
    tree.write("b.md", "[second](second.txt)\n");

    BrokenLinkCheckerInput input;
    input.selected_paths = {tree.root()};
    BrokenLinkCheckerOptions one_file;
    one_file.maximum_files = 1U;
    const auto file_limited = value_of(check_broken_links(input, one_file));
    CHECK(file_limited.files_scanned == 1U);
    CHECK(file_limited.files_truncated);

    BrokenLinkCheckerOptions one_entry;
    one_entry.maximum_directory_entries = 1U;
    const auto entry_limited = value_of(check_broken_links(input, one_entry));
    CHECK(entry_limited.files_truncated);

    BrokenLinkCheckerInput selected_file;
    selected_file.selected_paths = {tree.root() / "a.md"};
    BrokenLinkCheckerOptions tiny_file;
    tiny_file.maximum_file_bytes = 1U;
    const auto byte_limited = value_of(check_broken_links(selected_file, tiny_file));
    CHECK(byte_limited.files_scanned == 0U);
    CHECK(byte_limited.files_truncated);

    BrokenLinkCheckerInput remote_input;
    remote_input.supplied_urls = {"https://links.example.com/a", "https://links.example.com/b"};
    BrokenLinkCheckerOptions remote_limited;
    remote_limited.user_confirmed_network_access = true;
    remote_limited.maximum_remote_urls = 1U;
    const RedirectHopFetcher fetcher = [](std::string_view,
                                          std::stop_token) -> OperationResult<RedirectHopResponse> {
        return RedirectHopResponse{200, std::nullopt};
    };
    const auto remote_report =
        value_of(check_broken_links_with_fetcher(remote_input, fetcher, remote_limited));
    CHECK(remote_report.unique_remote_urls_checked == 1U);
    CHECK(
        std::count_if(remote_report.findings.begin(), remote_report.findings.end(), [](const auto& finding) {
            return finding.status == BrokenLinkStatus::not_checked_limit;
        }) == 1);
}
