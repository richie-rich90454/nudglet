// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/email_thread_cleaner.h"

#include <catch2/catch_test_macros.hpp>

#include <string>
#include <string_view>
#include <variant>

namespace email = nudglet::diagnostics;

TEST_CASE("Email Thread Cleaner removes only reply headers followed by quote evidence") {
    const std::string ambiguous =
        "On Tue, 2 Dec 2026, Pat Example wrote:\nThis is my new message, not a quoted block.\n";
    const auto ambiguous_result = email::clean_email_thread(ambiguous);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(ambiguous_result));
    const auto& ambiguous_report = std::get<email::EmailThreadCleanerReport>(ambiguous_result);
    CHECK(ambiguous_report.cleaned_text == ambiguous);
    CHECK(ambiguous_report.removals.empty());

    const std::string inline_reply =
        "Latest answer.\n\nOn Tue, Pat wrote:\n> Earlier answer.\n> Earlier detail.\n\n"
        "A new inline response remains.";
    const auto inline_result = email::clean_email_thread(inline_reply);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(inline_result));
    const auto& inline_report = std::get<email::EmailThreadCleanerReport>(inline_result);
    CHECK(inline_report.cleaned_text == "Latest answer.\n\nA new inline response remains.");
    REQUIRE(inline_report.removals.size() == 1U);
    CHECK(inline_report.removals.front().original_text ==
          "On Tue, Pat wrote:\n> Earlier answer.\n> Earlier detail.\n");

    const std::string repeated_quotes =
        "Current update.\n\nOn Tue, Pat wrote:\n> First quoted message.\n> Its second line.\n"
        "On Mon, Lee wrote:\n> Earlier quoted message.\n> Its second line.\n";
    const auto repeated_result = email::clean_email_thread(repeated_quotes);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(repeated_result));
    const auto& repeated_report = std::get<email::EmailThreadCleanerReport>(repeated_result);
    CHECK(repeated_report.cleaned_text == "Current update.\n\n");
    REQUIRE(repeated_report.removals.size() == 1U);
    CHECK(repeated_report.removals.front().removed_lines == 6U);
}

TEST_CASE("Email Thread Cleaner records exact original byte spans with mixed line endings") {
    const std::string input = "Reply.\r\n\r\nOn Tue, Pat wrote:\r\n> Old one.\n> Old two.\r\n";
    const auto result = email::clean_email_thread(input);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(result));
    const auto& report = std::get<email::EmailThreadCleanerReport>(result);
    REQUIRE(report.removals.size() == 1U);
    const auto& removal = report.removals.front();
    CHECK(removal.original_byte_end - removal.original_byte_start == removal.original_text.size());
    CHECK(std::string_view(input).substr(removal.original_byte_start,
                                         removal.original_byte_end - removal.original_byte_start) ==
          removal.original_text);
    CHECK(removal.first_line == 3U);
    CHECK(removal.last_line == 5U);
    CHECK(input == "Reply.\r\n\r\nOn Tue, Pat wrote:\r\n> Old one.\n> Old two.\r\n");
}

TEST_CASE("Email Thread Cleaner rejects NUL bytes that text controls cannot represent") {
    const std::string input{"Safe\0hidden", 11U};
    const auto result = email::clean_email_thread(input);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<nudglet::OperationError>(result).message.find("NUL") != std::string::npos);
}

TEST_CASE("Email Thread Cleaner strips only a forwarded marker with a plausible header block") {
    const std::string ambiguous =
        "FYI\n---------- Forwarded message ---------\nSubject: A body line\n\nPlease review.";
    const auto ambiguous_result = email::clean_email_thread(ambiguous);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(ambiguous_result));
    CHECK(std::get<email::EmailThreadCleanerReport>(ambiguous_result).cleaned_text == ambiguous);

    const std::string forwarded =
        "FYI\n\n---------- Forwarded message ---------\nFrom: Pat Example\n"
        "Date: Tue, 2 Dec 2026\nSubject: Draft\n\tcontinued subject\n\nThe forwarded body.";
    const auto forwarded_result = email::clean_email_thread(forwarded);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(forwarded_result));
    const auto& report = std::get<email::EmailThreadCleanerReport>(forwarded_result);
    CHECK(report.cleaned_text == "FYI\n\n\nThe forwarded body.");
    REQUIRE(report.removals.size() == 1U);
    CHECK(report.removals.front().kind == email::EmailThreadRemovalKind::forwarding_headers);
    CHECK(report.removals.front().original_text ==
          "---------- Forwarded message ---------\nFrom: Pat Example\nDate: Tue, 2 Dec 2026\n"
          "Subject: Draft\n\tcontinued subject\n");

    const std::string ambiguous_original =
        "Please keep this label.\nOriginal Message\nThis sentence is still part of the current note.\n";
    const auto ambiguous_original_result = email::clean_email_thread(ambiguous_original);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(ambiguous_original_result));
    CHECK(std::get<email::EmailThreadCleanerReport>(ambiguous_original_result).cleaned_text ==
          ambiguous_original);
}

TEST_CASE("Email Thread Cleaner bounds signature recognition to short terminal signatures") {
    std::string body_with_marker = "The marker is part of this body.\n--\n";
    for (std::size_t line = 0U; line < 11U; ++line) body_with_marker.append("Body line.\n");
    const auto body_result = email::clean_email_thread(body_with_marker);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(body_result));
    CHECK(std::get<email::EmailThreadCleanerReport>(body_result).cleaned_text == body_with_marker);

    const auto signature = email::clean_email_thread("Regards,\nAlex\n-- \nAlex Example\nPhone: 555-0100\n");
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(signature));
    const auto& signature_report = std::get<email::EmailThreadCleanerReport>(signature);
    CHECK(signature_report.cleaned_text == "Regards,\nAlex\n");
    REQUIRE(signature_report.removals.size() == 1U);
    CHECK(signature_report.removals.front().original_text == "-- \nAlex Example\nPhone: 555-0100\n");
}

TEST_CASE("Email Thread Cleaner requires mailing-list footer text to be terminal boilerplate") {
    const std::string message_text =
        "To unsubscribe, reply to this message with STOP.\nPlease do not change my account.\n";
    const auto message = email::clean_email_thread(message_text);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(message));
    CHECK(std::get<email::EmailThreadCleanerReport>(message).cleaned_text == message_text);

    const std::string footer =
        "The meeting starts at noon.\n\nTo unsubscribe from this mailing list, click here.\n"
        "https://example.invalid/unsubscribe\n";
    const auto footer_result = email::clean_email_thread(footer);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(footer_result));
    const auto& footer_report = std::get<email::EmailThreadCleanerReport>(footer_result);
    CHECK(footer_report.cleaned_text == "The meeting starts at noon.\n\n");
    REQUIRE(footer_report.removals.size() == 1U);
    CHECK(footer_report.removals.front().kind == email::EmailThreadRemovalKind::mailing_list_boilerplate);
    CHECK(footer_report.removals.front().original_text ==
          "To unsubscribe from this mailing list, click here.\nhttps://example.invalid/unsubscribe\n");
}

TEST_CASE("Email Thread Cleaner deduplicates normalized repeated footer lines only at the tail") {
    const std::string input =
        "This email is confidential and intended for its recipient.\n"
        "If you received this message in error, please delete it.\n"
        "THIS EMAIL   IS CONFIDENTIAL AND INTENDED FOR ITS RECIPIENT.\n";
    const auto result = email::clean_email_thread(input);
    REQUIRE(std::holds_alternative<email::EmailThreadCleanerReport>(result));
    const auto& report = std::get<email::EmailThreadCleanerReport>(result);
    CHECK(report.cleaned_text ==
          "This email is confidential and intended for its recipient.\n"
          "If you received this message in error, please delete it.\n");
    REQUIRE(report.removals.size() == 1U);
    CHECK(report.removals.front().kind == email::EmailThreadRemovalKind::duplicate_footer);
    CHECK(report.removals.front().original_text ==
          "THIS EMAIL   IS CONFIDENTIAL AND INTENDED FOR ITS RECIPIENT.\n");
}

