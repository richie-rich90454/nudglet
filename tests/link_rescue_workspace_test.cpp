// SPDX-License-Identifier: GPL-3.0-only
#include "app/desktop/link_rescue_workspace_policy.h"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <vector>

namespace {

using nudglet::OperationErrorCode;
using nudglet::desktop::LinkRescueResolutionReview;
using nudglet::desktop::format_link_rescue_review_targets;
using nudglet::desktop::kLinkRescueNetworkDisclosure;
using nudglet::desktop::link_rescue_failure_presentation;
using nudglet::desktop::sanitize_link_rescue_review_text;

TEST_CASE("Link Rescue desktop resolution requires fresh explicit consent") {
    const std::string source = "https://short.example/a?campaign=private";
    const std::vector<std::string> targets{
        "https://short.example/a?campaign=private",
        "https://cdn.example/landing?step=2",
    };
    LinkRescueResolutionReview review;

    CHECK_FALSE(review.matches(source));
    CHECK_FALSE(review.set_consent(source, true));
    CHECK_FALSE(review.authorize_and_consume(source).has_value());

    review.prepare(source, targets);
    CHECK(review.matches(source));
    CHECK_FALSE(review.consented_for(source));
    CHECK_FALSE(review.authorize_and_consume(source).has_value());

    REQUIRE(review.set_consent(source, true));
    CHECK(review.consented_for(source));
    const auto authorized = review.authorize_and_consume(source);
    REQUIRE(authorized.has_value());
    CHECK(*authorized == targets);
    CHECK_FALSE(review.consented_for(source));
    CHECK_FALSE(review.authorize_and_consume(source).has_value());
}

TEST_CASE("Link Rescue desktop review binds consent to the exact source and prepared targets") {
    LinkRescueResolutionReview review;
    const std::string source = "https://short.example/a?token=one";
    const std::vector<std::string> prepared{"https://short.example/a?token=one"};
    review.prepare(source, prepared);
    REQUIRE(review.set_consent(source, true));

    CHECK_FALSE(review.matches("https://short.example/a?token=two"));
    CHECK_FALSE(review.authorize_and_consume("https://short.example/a?token=two").has_value());
    CHECK_FALSE(review.consented_for(source));

    REQUIRE(review.set_consent(source, true));
    review.invalidate();
    CHECK(review.targets().empty());
    CHECK_FALSE(review.consented_for(source));
    CHECK_FALSE(review.authorize_and_consume(source).has_value());

    review.prepare(source, {});
    CHECK_FALSE(review.matches(source));
    CHECK_FALSE(review.set_consent(source, true));
}

TEST_CASE("Link Rescue desktop destination review discloses query data and sanitizes deceptive text") {
    std::string target = "https://public.example/path?token=private&mail=user@example.org";
    target.append("\xE2\x80\xAE").append("txt");
    const auto preview = format_link_rescue_review_targets({target});
    CHECK(preview.find("/path?token=private&mail=user\\x40example.org") != std::string::npos);
    CHECK(preview.find("\\u202E") != std::string::npos);
    CHECK(preview.find("\xE2\x80\xAE") == std::string::npos);

    const std::string controls = "first\nsecond\tthird";
    CHECK(sanitize_link_rescue_review_text(controls) == "first second third");
    CHECK(kLinkRescueNetworkDisclosure.find("including path and query") != std::string_view::npos);
    CHECK(kLinkRescueNetworkDisclosure.find("Hosts can log request metadata") != std::string_view::npos);
    CHECK(kLinkRescueNetworkDisclosure.find("Local/private destinations are blocked") != std::string_view::npos);
    CHECK(kLinkRescueNetworkDisclosure.find("no cookies or saved credentials") != std::string_view::npos);
}

TEST_CASE("Link Rescue desktop failure handling clears incomplete results on errors and cancellation") {
    const auto network_error = link_rescue_failure_presentation(OperationErrorCode::io_error, true);
    CHECK(network_error.clear_report);
    CHECK_FALSE(network_error.partial_result_available);
    CHECK(network_error.cancellation_message.empty());

    const auto background_cancel = link_rescue_failure_presentation(OperationErrorCode::cancelled, true);
    CHECK(background_cancel.clear_report);
    CHECK_FALSE(background_cancel.partial_result_available);
    CHECK(background_cancel.cancellation_message ==
          "Operation cancelled. No complete result is available.");

    const auto foreground_cancel = link_rescue_failure_presentation(OperationErrorCode::cancelled, false);
    CHECK(foreground_cancel.clear_report);
    CHECK_FALSE(foreground_cancel.partial_result_available);
    CHECK(foreground_cancel.cancellation_message == "Operation cancelled.");
}

} // namespace
