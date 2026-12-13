// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/link_rescue.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::clean_link_url;
using nudglet::diagnostics::clean_link_urls;
using nudglet::diagnostics::extract_canonical_url;
using nudglet::diagnostics::LinkRescueOptions;
using nudglet::diagnostics::LinkRescueResolutionOptions;
using nudglet::diagnostics::percent_decode_url_component;
using nudglet::diagnostics::resolve_short_links;

template <typename T> T value_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<T>(result));
    return std::get<T>(result);
}

template <typename T> OperationError error_of(const OperationResult<T>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Link Rescue normalizes URL structure and rejects unsafe authorities") {
    const auto result = clean_link_url(" HTTPS://ExAmPle.COM:443/a/./b/../%7euser?q=%7e#section ");
    const auto cleaned = value_of(result);

    CHECK(cleaned.url == "https://example.com/a/~user?q=~#section");
    CHECK(cleaned.removed_tracking_parameters == 0U);
    CHECK(cleaned.duplicate_parameters.empty());

    const auto credentialed = clean_link_url("https://person:secret@example.com/path");
    CHECK(error_of(credentialed).code == OperationErrorCode::invalid_input);

    const auto unsupported = clean_link_url("ftp://example.com/file");
    CHECK(error_of(unsupported).code == OperationErrorCode::unsupported);
}

TEST_CASE("Link Rescue removes known tracking keys and preserves functional query data") {
    const auto result =
        clean_link_url("https://example.com/"
                       "p?utm_source=private&id=a%2Fb&gclid=private&id=two&feature=a+b&ref=keep#details");
    const auto cleaned = value_of(result);

    CHECK(cleaned.url == "https://example.com/p?id=a%2Fb&id=two&feature=a+b&ref=keep#details");
    CHECK(cleaned.removed_tracking_parameters == 2U);
    REQUIRE(cleaned.duplicate_parameters.size() == 1U);
    CHECK(cleaned.duplicate_parameters[0].name == "id");
    CHECK(cleaned.duplicate_parameters[0].first_occurrence == 2U);
    CHECK(cleaned.duplicate_parameters[0].duplicate_occurrence == 4U);

    LinkRescueOptions preserve_tracking;
    preserve_tracking.remove_tracking_parameters = false;
    const auto preserved_result =
        clean_link_url("https://example.com/?UTM_Source=campaign&x=1", preserve_tracking);
    const auto preserved = value_of(preserved_result);
    CHECK(preserved.url == "https://example.com/?UTM_Source=campaign&x=1");
    CHECK(preserved.removed_tracking_parameters == 0U);
}

TEST_CASE("Link Rescue detects duplicate decoded names without exposing values") {
    const auto result = clean_link_url("https://example.com/?id=first&%69d=second&ID=case-sensitive");
    const auto cleaned = value_of(result);

    CHECK(cleaned.url == "https://example.com/?id=first&id=second&ID=case-sensitive");
    REQUIRE(cleaned.duplicate_parameters.size() == 1U);
    CHECK(cleaned.duplicate_parameters[0].name == "id");
    CHECK(cleaned.duplicate_parameters[0].first_occurrence == 1U);
    CHECK(cleaned.duplicate_parameters[0].duplicate_occurrence == 2U);

    LinkRescueOptions duplicates_disabled;
    duplicates_disabled.detect_duplicate_parameters = false;
    const auto disabled_result = clean_link_url("https://example.com/?id=one&id=two", duplicates_disabled);
    const auto disabled = value_of(disabled_result);
    CHECK(disabled.duplicate_parameters.empty());
}

TEST_CASE("Link Rescue bounds aggregate duplicate-parameter output") {
    using namespace nudglet::diagnostics;
    constexpr std::size_t kUrls = 7U;
    constexpr std::size_t kParametersPerUrl = 3'001U;
    std::string query = "https://e.co/?a";
    for (std::size_t index = 1U; index < kParametersPerUrl; ++index) {
        query += "&a";
    }
    const std::vector<std::string> urls(kUrls, query);

    const auto result = clean_link_urls(urls);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<nudglet::OperationError>(result).message.find("20,000") != std::string::npos);
}

TEST_CASE("Link Rescue component decoding decodes escapes without changing component boundaries") {
    const auto decoded_result = percent_decode_url_component("caf%C3%A9%2Fpath+value");
    CHECK(value_of(decoded_result) == "caf\xC3\xA9/path+value");

    const auto delimiters_result = percent_decode_url_component("%3F%26%3D");
    CHECK(value_of(delimiters_result) == "?&=");

    CHECK(error_of(percent_decode_url_component("%")).code == OperationErrorCode::invalid_input);
    CHECK(error_of(percent_decode_url_component("%GG")).code == OperationErrorCode::invalid_input);
    CHECK(error_of(percent_decode_url_component("%00")).code == OperationErrorCode::invalid_input);
    CHECK(error_of(percent_decode_url_component("%C3%28")).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Link Rescue extracts and normalizes canonical links from HTML") {
    constexpr std::string_view html =
        "<html><head>"
        "<!-- <link rel=\"canonical\" href=\"https://ignored.example/\"> -->"
        "<script>const fake = '<link rel=canonical href=\"https://ignored.example/\">';</script>"
        "<link href='https://EXAMPLE.com:443/a/../page?utm_source=private&amp;id=7' "
        "rel='alternate canonical'>"
        "</head></html>";
    const auto result = extract_canonical_url(html);
    const auto extracted = value_of(result);

    REQUIRE(extracted.url.has_value());
    CHECK(*extracted.url == "https://example.com/page?id=7");
    CHECK(extracted.canonical_link_count == 1U);
}

TEST_CASE("Link Rescue accepts equivalent canonical links and rejects conflicting destinations") {
    constexpr std::string_view equivalent =
        "<link rel=canonical href='https://example.com/page?utm_medium=x&amp;id=1'>"
        "<link href='HTTPS://EXAMPLE.COM:443/page?id=1' rel='CANONICAL'>";
    const auto equivalent_result = extract_canonical_url(equivalent);
    const auto extracted = value_of(equivalent_result);
    REQUIRE(extracted.url.has_value());
    CHECK(*extracted.url == "https://example.com/page?id=1");
    CHECK(extracted.canonical_link_count == 2U);

    constexpr std::string_view conflicting = "<link rel=canonical href='https://example.com/one'>"
                                             "<link rel=canonical href='https://example.com/two'>";
    const auto conflict_result = extract_canonical_url(conflicting);
    CHECK(error_of(conflict_result).code == OperationErrorCode::invalid_input);

    constexpr std::string_view no_candidate = "<link rel=stylesheet href='https://example.com/style.css'>";
    const auto empty_result = extract_canonical_url(no_candidate);
    const auto empty = value_of(empty_result);
    CHECK_FALSE(empty.url.has_value());
    CHECK(empty.canonical_link_count == 0U);
}

TEST_CASE("Link Rescue requires explicit consent and a caller supplied resolver") {
    const std::vector<std::string> urls{"https://short.example/a"};
    LinkRescueResolutionOptions options;
    std::size_t calls = 0U;
    const auto resolver = [&calls](std::string_view,
                                   std::stop_token) -> OperationResult<std::optional<std::string>> {
        ++calls;
        return std::optional<std::string>{};
    };

    const auto denied_result = resolve_short_links(urls, resolver, options);
    CHECK(error_of(denied_result).code == OperationErrorCode::permission_denied);
    CHECK(calls == 0U);

    options.user_confirmed_network_access = true;
    const auto no_resolver_result =
        resolve_short_links(urls, nudglet::diagnostics::LinkRescueHopResolver{}, options);
    CHECK(error_of(no_resolver_result).code == OperationErrorCode::invalid_input);
    CHECK(calls == 0U);
}

TEST_CASE("Link Rescue follows absolute and relative redirects within one hop per request") {
    const std::vector<std::string> urls{"HTTPS://Short.Example:443/a/b?first=1"};
    LinkRescueResolutionOptions options;
    options.user_confirmed_network_access = true;
    std::vector<std::string> requested;
    const auto resolver = [&requested](std::string_view current,
                                       std::stop_token) -> OperationResult<std::optional<std::string>> {
        requested.emplace_back(current);
        if (requested.size() == 1U) {
            return std::optional<std::string>{"../landing?step=2"};
        }
        if (requested.size() == 2U) {
            return std::optional<std::string>{"//cdn.example/final"};
        }
        return std::optional<std::string>{};
    };

    const auto result = resolve_short_links(urls, resolver, options);
    const auto resolved = value_of(result);
    REQUIRE(resolved.size() == 1U);
    CHECK(resolved[0].final_url == "https://cdn.example/final");
    CHECK(resolved[0].redirect_count == 2U);
    CHECK((requested == std::vector<std::string>{"https://short.example/a/b?first=1",
                                                 "https://short.example/landing?step=2",
                                                 "https://cdn.example/final"}));
}

TEST_CASE("Link Rescue rejects redirect loops and enforces target and hop limits") {
    const std::vector<std::string> loop_urls{"https://short.example/start"};
    LinkRescueResolutionOptions options;
    options.user_confirmed_network_access = true;
    std::size_t loop_calls = 0U;
    const auto loop_resolver = [&loop_calls](std::string_view,
                                             std::stop_token) -> OperationResult<std::optional<std::string>> {
        ++loop_calls;
        return std::optional<std::string>{"/start"};
    };
    const auto loop_result = resolve_short_links(loop_urls, loop_resolver, options);
    CHECK(error_of(loop_result).code == OperationErrorCode::invalid_input);
    CHECK(loop_calls == 1U);

    const std::vector<std::string> two_urls{"https://short.example/one", "https://short.example/two"};
    options.maximum_targets = 1U;
    std::size_t limited_calls = 0U;
    const auto limited_resolver =
        [&limited_calls](std::string_view, std::stop_token) -> OperationResult<std::optional<std::string>> {
        ++limited_calls;
        return std::optional<std::string>{};
    };
    const auto targets_result = resolve_short_links(two_urls, limited_resolver, options);
    CHECK(error_of(targets_result).code == OperationErrorCode::invalid_input);
    CHECK(limited_calls == 0U);

    options.maximum_targets = 20U;
    options.maximum_redirects = 1U;
    std::size_t redirect_calls = 0U;
    const auto redirect_resolver =
        [&redirect_calls](std::string_view, std::stop_token) -> OperationResult<std::optional<std::string>> {
        ++redirect_calls;
        return std::optional<std::string>{redirect_calls == 1U ? "/one" : "/two"};
    };
    const auto redirects_result = resolve_short_links(loop_urls, redirect_resolver, options);
    CHECK(error_of(redirects_result).code == OperationErrorCode::unsupported);
    CHECK(redirect_calls == 2U);
}

TEST_CASE("Link Rescue short-link resolution observes cancellation before and during resolution") {
    const std::vector<std::string> urls{"https://short.example/start"};
    LinkRescueResolutionOptions options;
    options.user_confirmed_network_access = true;

    std::stop_source pre_cancelled;
    pre_cancelled.request_stop();
    std::size_t calls = 0U;
    const auto resolver = [&calls](std::string_view,
                                   std::stop_token) -> OperationResult<std::optional<std::string>> {
        ++calls;
        return std::optional<std::string>{};
    };
    const auto pre_cancelled_result = resolve_short_links(urls, resolver, options, pre_cancelled.get_token());
    CHECK(error_of(pre_cancelled_result).code == OperationErrorCode::cancelled);
    CHECK(calls == 0U);

    std::stop_source cancelled_by_resolver;
    const auto cancelling_resolver =
        [&cancelled_by_resolver, &calls](std::string_view,
                                         std::stop_token) -> OperationResult<std::optional<std::string>> {
        ++calls;
        cancelled_by_resolver.request_stop();
        return std::optional<std::string>{"/next"};
    };
    const auto mid_resolution_result =
        resolve_short_links(urls, cancelling_resolver, options, cancelled_by_resolver.get_token());
    CHECK(error_of(mid_resolution_result).code == OperationErrorCode::cancelled);
    CHECK(calls == 1U);
}

TEST_CASE("Link Rescue cleanup batches are bounded and cancellation is reported") {
    const std::vector<std::string> urls{"https://example.com/?utm_source=x", "https://example.org/?id=1"};
    const auto result = clean_link_urls(urls);
    const auto cleaned = value_of(result);
    REQUIRE(cleaned.size() == 2U);
    CHECK(cleaned[0].url == "https://example.com/");
    CHECK(cleaned[1].url == "https://example.org/?id=1");

    std::stop_source source;
    source.request_stop();
    const auto cancelled_result = clean_link_urls(urls, {}, source.get_token());
    CHECK(error_of(cancelled_result).code == OperationErrorCode::cancelled);
}

} // namespace
