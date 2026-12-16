// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/capabilities/capability_registry.h"
#include "nudglet/diagnostics/citation_auditor.h"
#include "nudglet/diagnostics/csv_repair.h"
#include "nudglet/diagnostics/drive_preflight.h"
#include "nudglet/diagnostics/email_thread_cleaner.h"
#include "nudglet/diagnostics/file_identity.h"
#include "nudglet/diagnostics/markdown_asset_auditor.h"
#include "nudglet/diagnostics/markdown_repair.h"
#include "nudglet/diagnostics/natural_rewrite.h"
#include "nudglet/diagnostics/terminology_auditor.h"
#include "nudglet/diagnostics/text_cleanup.h"
#include "nudglet/diagnostics/text_compare.h"
#include "nudglet/diagnostics/text_secret_scrubber.h"
#include "nudglet/diagnostics/unicode_detective.h"
#include "nudglet/operation/operation_model.h"
#include "nudglet/operation/operation_result.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#if defined(__linux__)
#include <sys/xattr.h>
#include <unistd.h>
#endif

namespace {

class TemporaryDirectory {
  public:
    TemporaryDirectory() {
        const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
        path_ = std::filesystem::temp_directory_path() / ("nudglet-test-" + std::to_string(suffix));
        std::filesystem::create_directories(path_);
    }

    ~TemporaryDirectory() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }

    [[nodiscard]] const std::filesystem::path& path() const noexcept { return path_; }

  private:
    std::filesystem::path path_;
};

void write_bytes(const std::filesystem::path& path, std::string_view bytes) {
    std::ofstream output(path, std::ios::binary);
    REQUIRE(output);
    output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    REQUIRE(output.good());
}

TEST_CASE("Capability registry exposes 100 unique lightweight descriptors") {
    const auto capabilities = nudglet::capabilities::all_capabilities();

    REQUIRE(capabilities.size() == 100);
    std::unordered_set<std::string_view> identifiers;
    for (const auto& capability : capabilities) {
        const auto& descriptor = capability.descriptor;
        CHECK_FALSE(descriptor.identifier.empty());
        CHECK_FALSE(descriptor.name.empty());
        CHECK_FALSE(descriptor.description.empty());
        CHECK_FALSE(descriptor.documentation_reference.empty());
        CHECK(identifiers.insert(descriptor.identifier).second);
    }

    const auto* unicode = nudglet::capabilities::find_capability("nudglet.capability.031");
    REQUIRE(unicode != nullptr);
    CHECK(unicode->descriptor.name == "Unicode Detective");
    CHECK(unicode->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(unicode->descriptor.metadata_complete);
    for (const auto identifier :
         {"nudglet.capability.031", "nudglet.capability.032", "nudglet.capability.033",
          "nudglet.capability.034", "nudglet.capability.035", "nudglet.capability.036",
          "nudglet.capability.071", "nudglet.capability.075"}) {
        const auto* capability = nudglet::capabilities::find_capability(identifier);
        REQUIRE(capability != nullptr);
        const auto& permissions = capability->descriptor.required_permissions;
        CHECK(std::find(permissions.begin(), permissions.end(),
                        nudglet::capabilities::PermissionRequirement::read_local_files) != permissions.end());
    }

    const auto* text_cleanup = nudglet::capabilities::find_capability("nudglet.capability.032");
    REQUIRE(text_cleanup != nullptr);
    CHECK(text_cleanup->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(text_cleanup->descriptor.metadata_complete);

    const auto* natural_rewrite = nudglet::capabilities::find_capability("nudglet.capability.033");
    REQUIRE(natural_rewrite != nullptr);
    CHECK(natural_rewrite->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(natural_rewrite->descriptor.metadata_complete);
    CHECK(natural_rewrite->descriptor.supports_preview);

    const auto* terminology = nudglet::capabilities::find_capability("nudglet.capability.034");
    REQUIRE(terminology != nullptr);
    CHECK(terminology->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(terminology->descriptor.metadata_complete);

    const auto* text_compare = nudglet::capabilities::find_capability("nudglet.capability.035");
    REQUIRE(text_compare != nullptr);
    CHECK(text_compare->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(text_compare->descriptor.metadata_complete);
    CHECK(text_compare->descriptor.supports_preview);
    CHECK(text_compare->descriptor.supports_cancellation);

    const auto* citation_auditor = nudglet::capabilities::find_capability("nudglet.capability.036");
    REQUIRE(citation_auditor != nullptr);
    CHECK(citation_auditor->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(citation_auditor->descriptor.metadata_complete);
    CHECK(citation_auditor->descriptor.supports_cancellation);

    const auto* markdown_repair = nudglet::capabilities::find_capability("nudglet.capability.037");
    REQUIRE(markdown_repair != nullptr);
    CHECK(markdown_repair->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(markdown_repair->descriptor.metadata_complete);
    CHECK(markdown_repair->descriptor.supports_preview);
    CHECK(markdown_repair->descriptor.supports_cancellation);

    const auto* markdown_asset_auditor = nudglet::capabilities::find_capability("nudglet.capability.038");
    REQUIRE(markdown_asset_auditor != nullptr);
    CHECK(markdown_asset_auditor->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(markdown_asset_auditor->descriptor.metadata_complete);
    CHECK(markdown_asset_auditor->descriptor.supports_batch);
    CHECK(markdown_asset_auditor->descriptor.supports_cancellation);

    const auto* email_thread_cleaner = nudglet::capabilities::find_capability("nudglet.capability.039");
    REQUIRE(email_thread_cleaner != nullptr);
    CHECK(email_thread_cleaner->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(email_thread_cleaner->descriptor.metadata_complete);
    CHECK(email_thread_cleaner->descriptor.supports_preview);
    CHECK(email_thread_cleaner->descriptor.supports_cancellation);
    CHECK(email_thread_cleaner->descriptor.reversibility == nudglet::capabilities::Reversibility::read_only);

    const auto* secret_scrubber = nudglet::capabilities::find_capability("nudglet.capability.040");
    REQUIRE(secret_scrubber != nullptr);
    CHECK(secret_scrubber->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(secret_scrubber->descriptor.metadata_complete);
    CHECK(secret_scrubber->descriptor.supports_preview);
    CHECK(secret_scrubber->descriptor.supports_cancellation);
    CHECK(secret_scrubber->descriptor.reversibility == nudglet::capabilities::Reversibility::read_only);

    const auto* csv_repair = nudglet::capabilities::find_capability("nudglet.capability.042");
    REQUIRE(csv_repair != nullptr);
    CHECK(csv_repair->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(csv_repair->descriptor.metadata_complete);
    CHECK(csv_repair->descriptor.supports_preview);
    CHECK(csv_repair->descriptor.supports_cancellation);
    CHECK(csv_repair->descriptor.reversibility == nudglet::capabilities::Reversibility::read_only);

    const auto* file_identity = nudglet::capabilities::find_capability("nudglet.capability.071");
    REQUIRE(file_identity != nullptr);
    CHECK(std::find(file_identity->descriptor.supported_input_formats.begin(),
                    file_identity->descriptor.supported_input_formats.end(),
                    "PDF (.pdf)") != file_identity->descriptor.supported_input_formats.end());
    CHECK(std::find(file_identity->descriptor.supported_input_formats.begin(),
                    file_identity->descriptor.supported_input_formats.end(),
                    "MP4-family media (.mp4, .m4v, .mov, .3gp, .3g2)") !=
          file_identity->descriptor.supported_input_formats.end());

    const auto batch_queue = nudglet::capabilities::find_capability("nudglet.capability.100");
    REQUIRE(batch_queue != nullptr);
    CHECK(batch_queue->descriptor.name == "Batch Action Queue");
    CHECK(batch_queue->descriptor.implementation_state ==
          nudglet::capabilities::ImplementationState::in_progress);
    CHECK(batch_queue->descriptor.metadata_complete);
}

TEST_CASE("Capability registry searches names, keywords, and categories") {
    const auto unicode_matches = nudglet::capabilities::search_capabilities("confusable");
    const auto category_matches = nudglet::capabilities::search_capabilities("PDF and document diagnostics");
    const auto empty_matches = nudglet::capabilities::search_capabilities("");

    REQUIRE(unicode_matches.size() == 2);
    CHECK(unicode_matches[0]->descriptor.identifier == "nudglet.capability.031");
    CHECK(unicode_matches[1]->descriptor.identifier == "nudglet.capability.063");
    CHECK(category_matches.size() == 10);
    CHECK(empty_matches.empty());
}

TEST_CASE("Shared operation model carries request, planning, progress, and cancellation data") {
    nudglet::OperationRequest request{"nudglet.capability.031", {}, {{"input", "stdin"}}};
    nudglet::OperationPlan plan{
        "Inspect UTF-8 text", {}, {}, {}, false, nudglet::capabilities::Reversibility::read_only};
    std::stop_source stop_source;
    nudglet::OperationContext context{stop_source.get_token(), nullptr};

    CHECK(request.capability_id == "nudglet.capability.031");
    CHECK(request.options.at("input") == "stdin");
    CHECK(plan.reversibility == nudglet::capabilities::Reversibility::read_only);
    CHECK_FALSE(context.cancellation.stop_requested());
}

TEST_CASE("Text Cleanup normalizes Unicode spacing and line endings") {
    const nudglet::diagnostics::TextCleanupOptions options{.join_wrapped_lines = false};
    const auto result = nudglet::diagnostics::cleanup_text(
        "alpha\xc2\xa0\xe2\x80\x89  beta\r\n\r\nnext\xe2\x80\xa8line\r", options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TextCleanupReport>(result);
    CHECK(report.cleaned_text == "alpha beta\n\nnext\nline\n");
}

TEST_CASE("Text Cleanup removes copied formatting artifacts and normalizes quotes") {
    const auto result = nudglet::diagnostics::cleanup_text("\xef\xbb\xbf"
                                                           "A\xc2\xad"
                                                           "B\xe2\x80\x8b"
                                                           "\xe2\x81\xa0"
                                                           " \xe2\x80\x9cquoted\xe2\x80\x9d");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TextCleanupReport>(result);
    CHECK(report.cleaned_text == "AB \"quoted\"");
}

TEST_CASE("Text Cleanup joins wrapped prose and preserves list and code boundaries") {
    const auto result = nudglet::diagnostics::cleanup_text(
        "First line of a paragraph\r\ncontinuation here.\r\n\r\n- first item\r\n-  second item\r\n\r\n"
        "```\r\nkeep   spacing\r\n```\r\n");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TextCleanupReport>(result);
    CHECK(report.cleaned_text ==
          "First line of a paragraph continuation here.\n\n- first item\n- second item\n\n"
          "```\nkeep   spacing\n```\n");
}

TEST_CASE("Text Cleanup removes consecutive duplicate lines and collapses excessive blank lines") {
    const auto result =
        nudglet::diagnostics::cleanup_text("Title\r\nTitle\r\n\r\nLine one\r\nLine two\r\n\r\n\r\nEnd\r\n");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TextCleanupReport>(result);
    CHECK(report.cleaned_text == "Title\n\nLine one Line two\n\nEnd\n");
}

TEST_CASE("Text Cleanup can preserve quote style, copy artifacts, and repeated lines") {
    const nudglet::diagnostics::TextCleanupOptions options{.quote_style =
                                                               nudglet::diagnostics::QuoteStyle::preserve,
                                                           .remove_copied_formatting_artifacts = false,
                                                           .join_wrapped_lines = false,
                                                           .remove_consecutive_duplicate_lines = false};
    const std::string input = "\xe2\x80\x9cquoted\xe2\x80\x9d\nA\xe2\x80\x8b\nA\xe2\x80\x8b";
    const auto result = nudglet::diagnostics::cleanup_text(input, options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(result).cleaned_text == input);
}

TEST_CASE("Text Cleanup normalizes list markers without joining adjacent items") {
    const auto result = nudglet::diagnostics::cleanup_text("   \xe2\x80\xa2"
                                                           "first\r\n  1.  second\r\n-  third\r\n");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(result).cleaned_text ==
          "   - first\n  1. second\n- third\n");
}

TEST_CASE("Text Cleanup preserves Markdown emphasis that begins with an asterisk") {
    const auto result = nudglet::diagnostics::cleanup_text("*emphasis*\n-  list item");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(result).cleaned_text ==
          "*emphasis*\n- list item");
}

TEST_CASE("Text Cleanup preserves indented Markdown list continuations") {
    const auto result =
        nudglet::diagnostics::cleanup_text("- item\n  continuation\n  another continuation\n- next item");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(result));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(result).cleaned_text ==
          "- item\n  continuation\n  another continuation\n- next item");

    const auto multi_paragraph = nudglet::diagnostics::cleanup_text("- item\n\n  continuation paragraph");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(multi_paragraph));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(multi_paragraph).cleaned_text ==
          "- item\n\n  continuation paragraph");

    const auto after_code =
        nudglet::diagnostics::cleanup_text("- item\n  ```\n  code block\n  ```\n  continuation");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(after_code));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(after_code).cleaned_text ==
          "- item\n  ```\n  code block\n  ```\n  continuation");
}

TEST_CASE("Text Cleanup preserves Markdown tables and thematic breaks") {
    const auto table =
        nudglet::diagnostics::cleanup_text("| Name | Value |\n| --- | --- |\n| one | 1 |\n| two | 2 |");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(table));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(table).cleaned_text ==
          "| Name | Value |\n| --- | --- |\n| one | 1 |\n| two | 2 |");

    const auto one_column = nudglet::diagnostics::cleanup_text("| Name |\n| --- |\n| value |");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(one_column));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(one_column).cleaned_text ==
          "| Name |\n| --- |\n| value |");

    const auto rule = nudglet::diagnostics::cleanup_text("before\n---\nafter");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(rule));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(rule).cleaned_text == "before\n---\nafter");
}

TEST_CASE("Text Cleanup distinguishes line and paragraph separators and preserves tab-indented code") {
    const auto separators = nudglet::diagnostics::cleanup_text("left\xe2\x80\xa8right\xe2\x80\xa9next");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(separators));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(separators).cleaned_text == "left right\n\nnext");

    const auto code = nudglet::diagnostics::cleanup_text("\tconst  value = 1;\nnext line");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TextCleanupReport>(code));
    CHECK(std::get<nudglet::diagnostics::TextCleanupReport>(code).cleaned_text ==
          "\tconst  value = 1;\nnext line");
}

TEST_CASE("Text Cleanup rejects invalid UTF-8 and input above its byte limit") {
    const std::string invalid_utf8{"safe\xfftext", 9};
    const auto invalid_result = nudglet::diagnostics::cleanup_text(invalid_utf8);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid_result));
    CHECK(std::get<nudglet::OperationError>(invalid_result).code ==
          nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<nudglet::OperationError>(invalid_result).message.find("byte 4") != std::string::npos);

    const std::string oversized((1U << 20U) + 1U, 'x');
    const auto oversized_result = nudglet::diagnostics::cleanup_text(oversized);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized_result));
    CHECK(std::get<nudglet::OperationError>(oversized_result).code ==
          nudglet::OperationErrorCode::invalid_input);

    const std::string too_many_lines(nudglet::diagnostics::kTextCleanupMaximumLines + 1U, '\n');
    const auto line_limited_result = nudglet::diagnostics::cleanup_text(too_many_lines);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(line_limited_result));
    CHECK(std::get<nudglet::OperationError>(line_limited_result).code ==
          nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Email Thread Cleaner preserves the newest message and removes reply history") {
    const std::string input = "Thanks for the update.\r\n\r\nOn Tue, 2 Dec 2026, Pat Example wrote:\r\n> "
                              "Previous reply\r\n> Earlier detail\r\n";
    const auto result = nudglet::diagnostics::clean_email_thread(input);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(result));
    const auto& report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(result);
    CHECK(report.cleaned_text == "Thanks for the update.\r\n\r\n");
    CHECK(report.input_bytes == input.size());
    CHECK(report.output_bytes == report.cleaned_text.size());
    CHECK(report.removed_lines == 3U);
    REQUIRE(report.removals.size() == 1U);
    CHECK(report.removals.front().kind == nudglet::diagnostics::EmailThreadRemovalKind::quoted_history);
    CHECK(report.removals.front().first_line == 3U);
    CHECK(report.removals.front().last_line == 5U);
    CHECK(input.find("Previous reply") != std::string::npos);
}

TEST_CASE("Email Thread Cleaner detects terminal quote blocks but preserves inline quotes") {
    const auto tail_quote =
        nudglet::diagnostics::clean_email_thread("Our answer.\n\n> older line\n> older detail\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(tail_quote));
    CHECK(std::get<nudglet::diagnostics::EmailThreadCleanerReport>(tail_quote).cleaned_text ==
          "Our answer.\n\n");

    const std::string inline_reply =
        "I disagree with this part:\n> this is important\nThen please revise it.";
    const auto inline_result = nudglet::diagnostics::clean_email_thread(inline_reply);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(inline_result));
    const auto& inline_report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(inline_result);
    CHECK(inline_report.cleaned_text == inline_reply);
    CHECK(inline_report.removals.empty());

    const std::string no_separator = "Context follows:\n> quoted line one\n> quoted line two";
    const auto no_separator_result = nudglet::diagnostics::clean_email_thread(no_separator);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(no_separator_result));
    CHECK(std::get<nudglet::diagnostics::EmailThreadCleanerReport>(no_separator_result).cleaned_text ==
          no_separator);
}

TEST_CASE("Email Thread Cleaner strips forwarded headers while retaining the forwarded body") {
    const std::string input =
        "FYI, please review.\n\nBegin forwarded message:\nFrom: Pat Example\nDate: Tue, 2 Dec 2026\n"
        "Subject: Draft\n\nThe draft is attached.\n";
    const auto result = nudglet::diagnostics::clean_email_thread(input);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(result));
    const auto& report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(result);
    CHECK(report.cleaned_text == "FYI, please review.\n\n\nThe draft is attached.\n");
    REQUIRE(report.removals.size() == 1U);
    CHECK(report.removals.front().kind == nudglet::diagnostics::EmailThreadRemovalKind::forwarding_headers);
    CHECK(report.removals.front().first_line == 3U);
    CHECK(report.removals.front().last_line == 6U);
}

TEST_CASE("Email Thread Cleaner removes signatures, mailing-list boilerplate, and duplicate footers") {
    const auto signature = nudglet::diagnostics::clean_email_thread("Regards,\nAlex\n-- \nAlex Example\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(signature));
    const auto& signature_report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(signature);
    CHECK(signature_report.cleaned_text == "Regards,\nAlex\n");
    REQUIRE(signature_report.removals.size() == 1U);
    CHECK(signature_report.removals.front().kind == nudglet::diagnostics::EmailThreadRemovalKind::signature);

    const auto mobile = nudglet::diagnostics::clean_email_thread("Sent from my iPhone\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(mobile));
    CHECK(std::get<nudglet::diagnostics::EmailThreadCleanerReport>(mobile).cleaned_text.empty());

    const auto list = nudglet::diagnostics::clean_email_thread(
        "The meeting is at noon.\n\nTo unsubscribe from this mailing list, click here.\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(list));
    const auto& list_report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(list);
    CHECK(list_report.cleaned_text == "The meeting is at noon.\n\n");
    REQUIRE(list_report.removals.size() == 1U);
    CHECK(list_report.removals.front().kind ==
          nudglet::diagnostics::EmailThreadRemovalKind::mailing_list_boilerplate);

    const auto footer = nudglet::diagnostics::clean_email_thread(
        "Notice\nThis email is confidential and intended only for the recipient.\n"
        "This email is confidential and intended only for the recipient.\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(footer));
    const auto& footer_report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(footer);
    CHECK(footer_report.cleaned_text ==
          "Notice\nThis email is confidential and intended only for the recipient.\n");
    REQUIRE(footer_report.removals.size() == 1U);
    CHECK(footer_report.removals.front().kind ==
          nudglet::diagnostics::EmailThreadRemovalKind::duplicate_footer);

    const auto repeated_footer = nudglet::diagnostics::clean_email_thread(
        "Notice\nThis email is confidential and intended only for the recipient.\n"
        "This email is confidential and intended only for the recipient.\n"
        "This email is confidential and intended only for the recipient.\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(repeated_footer));
    const auto& repeated_footer_report =
        std::get<nudglet::diagnostics::EmailThreadCleanerReport>(repeated_footer);
    CHECK(repeated_footer_report.cleaned_text ==
          "Notice\nThis email is confidential and intended only for the recipient.\n");
    REQUIRE(repeated_footer_report.removals.size() == 1U);
    CHECK(repeated_footer_report.removals.front().removed_lines == 2U);
}

TEST_CASE("Email Thread Cleaner can preserve each category and keeps source newlines") {
    const std::string input = "Hello.\r\n\r\n> quoted\r\n> history\r\n-- \r\nAlex\r\n";
    const nudglet::diagnostics::EmailThreadCleanerOptions preserve_all{.remove_quoted_history = false,
                                                                       .remove_signatures = false,
                                                                       .remove_forwarding_headers = false,
                                                                       .remove_duplicate_footers = false,
                                                                       .remove_mailing_list_boilerplate =
                                                                           false};
    const auto result = nudglet::diagnostics::clean_email_thread(input, preserve_all);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::EmailThreadCleanerReport>(result));
    const auto& report = std::get<nudglet::diagnostics::EmailThreadCleanerReport>(result);
    CHECK(report.cleaned_text == input);
    CHECK(report.removed_lines == 0U);
    CHECK(report.removals.empty());
    CHECK(report.output_bytes == input.size());
}

TEST_CASE(
    "Email Thread Cleaner rejects invalid, oversized, and excessive-line input and supports cancellation") {
    const std::string invalid_utf8{"safe\xfftext", 9U};
    const auto invalid = nudglet::diagnostics::clean_email_thread(invalid_utf8);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const std::string oversized(nudglet::diagnostics::kEmailThreadCleanerMaximumInputBytes + 1U, 'x');
    const auto too_large = nudglet::diagnostics::clean_email_thread(oversized);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_large));
    CHECK(std::get<nudglet::OperationError>(too_large).code == nudglet::OperationErrorCode::invalid_input);

    const std::string too_many_lines(nudglet::diagnostics::kEmailThreadCleanerMaximumLines + 1U, '\n');
    const auto too_many = nudglet::diagnostics::clean_email_thread(too_many_lines);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_many));
    CHECK(std::get<nudglet::OperationError>(too_many).code == nudglet::OperationErrorCode::invalid_input);

    std::stop_source stop_source;
    stop_source.request_stop();
    const auto cancelled = nudglet::diagnostics::clean_email_thread("Hello", {}, stop_source.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Email Thread Cleaner observes cancellation during a bounded multi-line operation") {
    std::string input;
    input.reserve(nudglet::diagnostics::kEmailThreadCleanerMaximumInputBytes);
    for (std::size_t line = 0; line < 99'000U; ++line) {
        input.append("body text\n");
    }
    REQUIRE(input.size() <= nudglet::diagnostics::kEmailThreadCleanerMaximumInputBytes);

    std::stop_source stop_source;
    std::atomic<bool> entered{false};
    nudglet::OperationResult<nudglet::diagnostics::EmailThreadCleanerReport> result;
    std::thread worker([&]() {
        entered.store(true, std::memory_order_release);
        result = nudglet::diagnostics::clean_email_thread(input, {}, stop_source.get_token());
    });
    while (!entered.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    stop_source.request_stop();
    worker.join();

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Natural Rewrite reports writing metrics and deterministic safe suggestions") {
    const std::string input = "In order to make a decision, we can improve the result. The the result works.";
    const auto result = nudglet::diagnostics::analyze_natural_rewrite(input);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(result));
    const auto& report = std::get<nudglet::diagnostics::NaturalRewriteReport>(result);
    CHECK(report.word_count == 15);
    CHECK(report.sentence_count == 2);
    CHECK(report.average_sentence_words == Catch::Approx(7.5));
    CHECK(report.flesch_reading_ease.has_value());
    CHECK(report.flesch_kincaid_grade.has_value());
    CHECK(report.applied_suggestion_count == 3);
    CHECK(report.rewritten_text == "To decide, we can improve the result. The result works.");

    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::NaturalRewriteFindingKind::awkward_phrase;
          }) == 2);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::NaturalRewriteFindingKind::repeated_word;
          }) == 1);
    CHECK(input == "In order to make a decision, we can improve the result. The the result works.");
}

TEST_CASE("Natural Rewrite flags repeated sentences, long sentences, and variable sentence lengths") {
    const auto repetition = nudglet::diagnostics::analyze_natural_rewrite("This works. This works.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(repetition));
    const auto& repetition_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(repetition);
    CHECK(std::count_if(
              repetition_report.findings.begin(), repetition_report.findings.end(), [](const auto& finding) {
                  return finding.kind == nudglet::diagnostics::NaturalRewriteFindingKind::repeated_sentence;
              }) == 1);
    CHECK(repetition_report.rewritten_text == "This works. This works.");

    const auto long_sentence = nudglet::diagnostics::analyze_natural_rewrite(
        "One two three four five six seven eight nine ten eleven twelve thirteen fourteen fifteen sixteen "
        "seventeen eighteen nineteen twenty twentyone twentytwo twentythree twentyfour twentyfive twentysix "
        "twentyseven twentyeight twentynine thirty thirtyone thirtytwo thirtythree.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(long_sentence));
    const auto& long_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(long_sentence);
    CHECK(std::any_of(long_report.findings.begin(), long_report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::NaturalRewriteFindingKind::long_sentence;
    }));

    const auto variable = nudglet::diagnostics::analyze_natural_rewrite(
        "Short. This is a considerably longer sentence with many words for analysis. Tiny.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(variable));
    const auto& variable_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(variable);
    CHECK(std::any_of(
        variable_report.findings.begin(), variable_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::NaturalRewriteFindingKind::sentence_length_variation;
        }));
}

TEST_CASE("Natural Rewrite counts lowercase sentence starts and avoids decimal and abbreviation splits") {
    const auto lowercase = nudglet::diagnostics::analyze_natural_rewrite("alpha beta. gamma delta.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(lowercase));
    const auto& lowercase_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(lowercase);
    CHECK(lowercase_report.sentence_count == 2);
    CHECK(lowercase_report.average_sentence_words == Catch::Approx(2.0));

    const auto decimal =
        nudglet::diagnostics::analyze_natural_rewrite("The value is 1.25. this works. e.g. another example.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(decimal));
    CHECK(std::get<nudglet::diagnostics::NaturalRewriteReport>(decimal).sentence_count == 3);
}

TEST_CASE("Natural Rewrite reports mixed sentence-start capitalization without changing text") {
    using nudglet::diagnostics::NaturalRewriteFindingKind;
    const std::string mixed = "We start here. we continue here. Another line starts. Finally it ends.";

    const auto result = nudglet::diagnostics::analyze_natural_rewrite(mixed);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(result));
    const auto& report = std::get<nudglet::diagnostics::NaturalRewriteReport>(result);
    const auto style_findings =
        std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
            return finding.kind == NaturalRewriteFindingKind::style_consistency;
        });
    REQUIRE(style_findings == 1);
    const auto finding = std::find_if(report.findings.begin(), report.findings.end(), [](const auto& item) {
        return item.kind == NaturalRewriteFindingKind::style_consistency;
    });
    REQUIRE(finding != report.findings.end());
    CHECK(finding->original_text == "we");
    CHECK(finding->byte_offset == mixed.find("we continue"));
    CHECK_FALSE(finding->safe_to_apply);
    CHECK(finding->suggested_text.empty());
    CHECK(report.rewritten_text == mixed);

    const auto consistent = nudglet::diagnostics::analyze_natural_rewrite(
        "we start here. we continue here. we finish here.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(consistent));
    const auto& consistent_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(consistent);
    CHECK(std::none_of(
        consistent_report.findings.begin(), consistent_report.findings.end(), [](const auto& item) {
            return item.kind == NaturalRewriteFindingKind::style_consistency;
        }));

    const std::string accented = "Éclair commence. éclair continue. Élan conclut.";
    const auto accented_result = nudglet::diagnostics::analyze_natural_rewrite(accented);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(accented_result));
    const auto& accented_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(accented_result);
    const auto accented_finding = std::find_if(
        accented_report.findings.begin(), accented_report.findings.end(), [](const auto& item) {
            return item.kind == NaturalRewriteFindingKind::style_consistency;
        });
    REQUIRE(accented_finding != accented_report.findings.end());
    CHECK(accented_finding->byte_offset == accented.find("éclair"));
}

TEST_CASE("Natural Rewrite only auto-removes unambiguous repeated articles") {
    const auto grammatical =
        nudglet::diagnostics::analyze_natural_rewrite("I had had enough. That that matters.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(grammatical));
    const auto& grammatical_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(grammatical);
    CHECK(grammatical_report.rewritten_text == "I had had enough. That that matters.");
    CHECK(std::count_if(grammatical_report.findings.begin(), grammatical_report.findings.end(),
                        [](const auto& finding) {
                            return finding.kind ==
                                       nudglet::diagnostics::NaturalRewriteFindingKind::repeated_word &&
                                   !finding.safe_to_apply;
                        }) == 2);

    const auto article = nudglet::diagnostics::analyze_natural_rewrite("The the result is ready.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(article));
    CHECK(std::get<nudglet::diagnostics::NaturalRewriteReport>(article).rewritten_text ==
          "The result is ready.");
}

TEST_CASE("Natural Rewrite keeps grammar-sensitive phrases advisory and reports edit conflicts") {
    const auto agreement =
        nudglet::diagnostics::analyze_natural_rewrite("A large number of applicants is waiting.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(agreement));
    const auto& agreement_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(agreement);
    CHECK(agreement_report.rewritten_text == "A large number of applicants is waiting.");
    CHECK(std::any_of(
        agreement_report.findings.begin(), agreement_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::NaturalRewriteFindingKind::awkward_phrase &&
                   finding.suggested_text == "Many" && !finding.safe_to_apply;
        }));

    const auto overlap = nudglet::diagnostics::analyze_natural_rewrite("in in order to proceed.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(overlap));
    const auto& overlap_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(overlap);
    CHECK(overlap_report.rewritten_text == "in in order to proceed.");
    CHECK(
        std::none_of(overlap_report.findings.begin(), overlap_report.findings.end(), [](const auto& finding) {
            return finding.safe_to_apply &&
                   finding.kind != nudglet::diagnostics::NaturalRewriteFindingKind::sentence_length_variation;
        }));
}

TEST_CASE("Natural Rewrite handles UTF-8 offsets and rejects invalid or excessive input") {
    const auto multilingual = nudglet::diagnostics::analyze_natural_rewrite("你好。再见。");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(multilingual));
    const auto& multilingual_report = std::get<nudglet::diagnostics::NaturalRewriteReport>(multilingual);
    CHECK(multilingual_report.sentence_count == 2);
    CHECK_FALSE(multilingual_report.flesch_reading_ease.has_value());
    CHECK(multilingual_report.rewritten_text == "你好。再见。");

    const std::string invalid_utf8{"ok\xff", 3};
    const auto invalid = nudglet::diagnostics::analyze_natural_rewrite(invalid_utf8);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const std::string oversized(nudglet::diagnostics::kNaturalRewriteMaximumInputBytes + 1U, 'x');
    const auto too_large = nudglet::diagnostics::analyze_natural_rewrite(oversized);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_large));
    CHECK(std::get<nudglet::OperationError>(too_large).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Natural Rewrite respects phrase boundaries and handles empty or punctuation-only text") {
    const auto embedded = nudglet::diagnostics::analyze_natural_rewrite("disorder to proceed.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(embedded));
    CHECK(std::get<nudglet::diagnostics::NaturalRewriteReport>(embedded).findings.empty());

    const auto uppercase = nudglet::diagnostics::analyze_natural_rewrite("IN ORDER TO CONTINUE.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(uppercase));
    CHECK(std::get<nudglet::diagnostics::NaturalRewriteReport>(uppercase).rewritten_text == "TO CONTINUE.");

    const auto numeric = nudglet::diagnostics::analyze_natural_rewrite("123 456.");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(numeric));
    CHECK_FALSE(
        std::get<nudglet::diagnostics::NaturalRewriteReport>(numeric).flesch_reading_ease.has_value());

    for (const auto input : {std::string_view{}, std::string_view{"...?!"}}) {
        const auto result = nudglet::diagnostics::analyze_natural_rewrite(input);
        REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(result));
        const auto& report = std::get<nudglet::diagnostics::NaturalRewriteReport>(result);
        CHECK(report.word_count == 0);
        CHECK(report.sentence_count == 0);
        CHECK_FALSE(report.flesch_reading_ease.has_value());
        CHECK(report.rewritten_text == input);
    }
}

TEST_CASE("Natural Rewrite caps returned findings for highly repetitive input") {
    std::string input;
    for (std::size_t index = 0; index < nudglet::diagnostics::kNaturalRewriteMaximumFindings + 1U; ++index) {
        auto suffix_value = index;
        std::string word = "token";
        for (std::size_t character_index = 0; character_index < 4U; ++character_index) {
            word.push_back(static_cast<char>('a' + suffix_value % 26U));
            suffix_value /= 26U;
        }
        word.front() = 'T';
        input.append("In order to continue ").append(word).append(". ");
    }

    const auto result = nudglet::diagnostics::analyze_natural_rewrite(input);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::NaturalRewriteReport>(result));
    const auto& report = std::get<nudglet::diagnostics::NaturalRewriteReport>(result);
    CHECK(report.findings.size() == nudglet::diagnostics::kNaturalRewriteMaximumFindings);
    CHECK(report.findings_truncated);
    CHECK(report.applied_suggestion_count == nudglet::diagnostics::kNaturalRewriteMaximumFindings);
    CHECK(report.output_bytes < report.input_bytes);
}

TEST_CASE("Terminology Auditor reports preferred terms, capitalization, and mixed terminology") {
    using nudglet::diagnostics::TerminologyFindingKind;
    nudglet::diagnostics::TerminologyGlossary glossary;
    glossary.terms.push_back({"email", {"e-mail"}, true});

    const auto result = nudglet::diagnostics::audit_terminology("We use email and e-mail.", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TerminologyAuditReport>(result);
    REQUIRE(report.findings.size() == 2);
    CHECK(report.findings[0].kind == TerminologyFindingKind::conflicting_term);
    CHECK(report.findings[0].found_text == "email");
    CHECK(report.findings[0].preferred_term == "email");
    CHECK(report.findings[1].kind == TerminologyFindingKind::conflicting_term);
    CHECK(report.findings[1].found_text == "e-mail");

    const auto capitalization =
        nudglet::diagnostics::audit_terminology("EMAIL should be lowercase.", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(capitalization));
    const auto& capitalization_report =
        std::get<nudglet::diagnostics::TerminologyAuditReport>(capitalization);
    REQUIRE(capitalization_report.findings.size() == 1);
    CHECK(capitalization_report.findings.front().kind == TerminologyFindingKind::capitalization);

    const auto case_exempt = nudglet::diagnostics::audit_terminology(
        "EMAIL is allowed.", {{{"email", {"e-mail"}, false}}, {}, {}});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(case_exempt));
    CHECK(std::get<nudglet::diagnostics::TerminologyAuditReport>(case_exempt).findings.empty());
}

TEST_CASE("Terminology Auditor finds undefined abbreviations and accepts inline definitions") {
    using nudglet::diagnostics::TerminologyFindingKind;
    nudglet::diagnostics::TerminologyGlossary glossary;
    glossary.known_abbreviations = {"JSON", "HTTP"};

    const auto undefined =
        nudglet::diagnostics::audit_terminology("The API returns API data and JSON.", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(undefined));
    const auto& undefined_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(undefined);
    REQUIRE(undefined_report.findings.size() == 1);
    CHECK(undefined_report.findings.front().kind == TerminologyFindingKind::undefined_abbreviation);
    CHECK(undefined_report.findings.front().found_text == "API");

    const auto plural = nudglet::diagnostics::audit_terminology("The APIs handle more APIs.", {});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(plural));
    const auto& plural_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(plural);
    REQUIRE(plural_report.findings.size() == 1);
    CHECK(plural_report.findings.front().kind == TerminologyFindingKind::undefined_abbreviation);
    CHECK(plural_report.findings.front().found_text == "API");
    CHECK(plural_report.findings.front().byte_offset == 4);
    CHECK(plural_report.findings.front().byte_length == 3);

    auto glossary_defined = glossary;
    glossary_defined.abbreviations.push_back({"API", "Application Programming Interface"});
    const auto allowed =
        nudglet::diagnostics::audit_terminology("The API is defined in the glossary.", glossary_defined);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(allowed));
    CHECK(std::get<nudglet::diagnostics::TerminologyAuditReport>(allowed).findings.empty());

    const auto defined = nudglet::diagnostics::audit_terminology(
        "Application Programming Interface (API) is useful. API works.", {});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(defined));
    const auto& defined_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(defined);
    CHECK(defined_report.findings.empty());

    const auto expansion_after =
        nudglet::diagnostics::audit_terminology("API (Application Programming Interface) is useful.", {});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(expansion_after));
    CHECK(std::get<nudglet::diagnostics::TerminologyAuditReport>(expansion_after).findings.empty());

    const auto used_before_definition = nudglet::diagnostics::audit_terminology(
        "API is useful. Application Programming Interface (API) works.", {});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(used_before_definition));
    const auto& before_report =
        std::get<nudglet::diagnostics::TerminologyAuditReport>(used_before_definition);
    REQUIRE(before_report.findings.size() == 1);
    CHECK(before_report.findings.front().kind == TerminologyFindingKind::undefined_abbreviation);
    CHECK(before_report.findings.front().explanation.find("before its definition") != std::string::npos);
}

TEST_CASE("Terminology Auditor preserves UTF-8 byte offsets and validates glossary inputs") {
    nudglet::diagnostics::TerminologyGlossary glossary;
    glossary.terms.push_back({"email", {"e-mail"}, true});
    glossary.terms.push_back({"straße", {}, true});
    const auto utf8 = nudglet::diagnostics::audit_terminology("東京 e-mail is here.", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(utf8));
    const auto& utf8_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(utf8);
    REQUIRE(utf8_report.findings.size() == 1);
    CHECK(utf8_report.findings.front().byte_offset == 7);

    const auto unicode_casefold = nudglet::diagnostics::audit_terminology("STRASSE", glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(unicode_casefold));
    const auto& unicode_casefold_report =
        std::get<nudglet::diagnostics::TerminologyAuditReport>(unicode_casefold);
    REQUIRE(unicode_casefold_report.findings.size() == 1);
    CHECK(unicode_casefold_report.findings.front().kind ==
          nudglet::diagnostics::TerminologyFindingKind::capitalization);

    auto conflicting_glossary = glossary;
    conflicting_glossary.terms.push_back({"electronic mail", {"e-mail"}, true});
    const auto conflicting = nudglet::diagnostics::audit_terminology("e-mail", conflicting_glossary);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(conflicting));
    CHECK(std::get<nudglet::OperationError>(conflicting).code == nudglet::OperationErrorCode::invalid_input);

    const std::string invalid_utf8{"bad\xff", 4};
    const auto invalid = nudglet::diagnostics::audit_terminology(invalid_utf8, glossary);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const std::string oversized(nudglet::diagnostics::kTerminologyMaximumInputBytes + 1U, 'x');
    const auto too_large = nudglet::diagnostics::audit_terminology(oversized, {});
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_large));

    nudglet::diagnostics::TerminologyGlossary too_many_terms;
    for (std::size_t index = 0; index < nudglet::diagnostics::kTerminologyMaximumEntries + 1U; ++index) {
        too_many_terms.terms.push_back({"term" + std::to_string(index), {}, true});
    }
    const auto too_many = nudglet::diagnostics::audit_terminology("text", too_many_terms);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_many));
    CHECK(std::get<nudglet::OperationError>(too_many).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Terminology Auditor bounds the returned findings") {
    nudglet::diagnostics::TerminologyGlossary glossary;
    glossary.terms.push_back({"email", {"e-mail"}, true});
    std::string text;
    for (std::size_t index = 0; index < nudglet::diagnostics::kTerminologyMaximumFindings + 1U; ++index) {
        text.append("e-mail ");
    }
    const auto result = nudglet::diagnostics::audit_terminology(text, glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TerminologyAuditReport>(result);
    CHECK(report.findings.size() == nudglet::diagnostics::kTerminologyMaximumFindings);
    CHECK(report.findings_truncated);
}

TEST_CASE("Terminology Auditor handles many glossary terms and abbreviation candidates") {
    nudglet::diagnostics::TerminologyGlossary glossary;
    glossary.terms.push_back({"feature", {}, true});
    std::string text;
    constexpr std::size_t repetitions = 3000U;
    for (std::size_t index = 0; index < repetitions; ++index) {
        text.append("feature (AB) ");
    }

    const auto result = nudglet::diagnostics::audit_terminology(text, glossary);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::TerminologyAuditReport>(result);
    REQUIRE(report.findings.size() == 1);
    CHECK(report.findings.front().kind ==
          nudglet::diagnostics::TerminologyFindingKind::undefined_abbreviation);
    CHECK(report.findings.front().byte_offset == 9);

    std::string unmatched_parentheses;
    constexpr std::size_t unmatched_repetitions = 50'000U;
    for (std::size_t index = 0; index < unmatched_repetitions; ++index) {
        unmatched_parentheses.append("AB (");
    }
    const auto unmatched = nudglet::diagnostics::audit_terminology(unmatched_parentheses, {});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::TerminologyAuditReport>(unmatched));
    const auto& unmatched_report = std::get<nudglet::diagnostics::TerminologyAuditReport>(unmatched);
    REQUIRE(unmatched_report.findings.size() == 1);
    CHECK(unmatched_report.findings.front().kind ==
          nudglet::diagnostics::TerminologyFindingKind::undefined_abbreviation);
    CHECK(unmatched_report.findings.front().byte_offset == 0);
}

TEST_CASE("Text Compare reports word changes and applies selected changes to a preview") {
    using namespace nudglet::diagnostics;
    constexpr std::string_view original = "I like cats.";
    constexpr std::string_view revision = "I like dogs.";
    const auto compared = compare_text_revisions(original, revision);
    REQUIRE(std::holds_alternative<TextCompareReport>(compared));
    const auto& report = std::get<TextCompareReport>(compared);
    REQUIRE(report.changes.size() == 1);
    CHECK(report.changes.front().kind == TextChangeKind::replacement);
    CHECK(report.changes.front().original_offset == 7);
    CHECK(report.changes.front().original_text == "cats");
    CHECK(report.changes.front().revision_text == "dogs");

    const auto rejected = preview_text_merge(original, revision, report, {});
    REQUIRE(std::holds_alternative<TextMergePreview>(rejected));
    CHECK(std::get<TextMergePreview>(rejected).merged_text == original);
    CHECK(std::get<TextMergePreview>(rejected).rejected_change_count == 1);

    const std::array<std::size_t, 1> accepted_ids{report.changes.front().id};
    const auto accepted = preview_text_merge(original, revision, report, accepted_ids);
    REQUIRE(std::holds_alternative<TextMergePreview>(accepted));
    CHECK(std::get<TextMergePreview>(accepted).merged_text == revision);
    CHECK(std::get<TextMergePreview>(accepted).accepted_change_count == 1);
}

TEST_CASE("Text Compare supports sentence and paragraph granularity and groups nearby changes") {
    using namespace nudglet::diagnostics;
    const auto sentence =
        compare_text_revisions("First sentence. Second sentence.", "First sentence! Second sentence.",
                               {TextCompareGranularity::sentence, 0});
    REQUIRE(std::holds_alternative<TextCompareReport>(sentence));
    CHECK(std::get<TextCompareReport>(sentence).changes.size() == 1);
    CHECK(std::get<TextCompareReport>(sentence).changes.front().original_text == "First sentence. ");

    const auto punctuation_run =
        compare_text_revisions("Really?! Next.", "Really?! Later.", {TextCompareGranularity::sentence, 0});
    REQUIRE(std::holds_alternative<TextCompareReport>(punctuation_run));
    REQUIRE(std::get<TextCompareReport>(punctuation_run).changes.size() == 1);
    CHECK(std::get<TextCompareReport>(punctuation_run).changes.front().original_text == "Next.");

    const auto cjk_sentence = compare_text_revisions("你好？！ 下一句。", "你好？！ 另一句。",
                                                     {TextCompareGranularity::sentence, 0});
    REQUIRE(std::holds_alternative<TextCompareReport>(cjk_sentence));
    REQUIRE(std::get<TextCompareReport>(cjk_sentence).changes.size() == 1);
    CHECK(std::get<TextCompareReport>(cjk_sentence).changes.front().original_text == "下一句。");

    const auto abbreviation = compare_text_revisions("Dr. Smith left. Next.", "Dr. Smith stayed. Next.",
                                                     {TextCompareGranularity::sentence, 0});
    REQUIRE(std::holds_alternative<TextCompareReport>(abbreviation));
    REQUIRE(std::get<TextCompareReport>(abbreviation).changes.size() == 1);
    CHECK(std::get<TextCompareReport>(abbreviation).changes.front().original_text == "Dr. Smith left. ");

    const auto empty_sentence = compare_text_revisions("", "Hello.", {TextCompareGranularity::sentence, 0});
    REQUIRE(std::holds_alternative<TextCompareReport>(empty_sentence));
    REQUIRE(std::get<TextCompareReport>(empty_sentence).changes.size() == 1);
    CHECK(std::get<TextCompareReport>(empty_sentence).changes.front().revision_text == "Hello.");

    const auto paragraph = compare_text_revisions("First paragraph.\n\nSecond paragraph.",
                                                  "First paragraph!\n\nSecond paragraph.",
                                                  {TextCompareGranularity::paragraph, 0});
    REQUIRE(std::holds_alternative<TextCompareReport>(paragraph));
    CHECK(std::get<TextCompareReport>(paragraph).changes.size() == 1);
    CHECK(std::get<TextCompareReport>(paragraph).changes.front().original_text == "First paragraph.\n\n");

    const auto nearby =
        compare_text_revisions("a b c d e f g", "A b c d e f G", {TextCompareGranularity::word, 11});
    REQUIRE(std::holds_alternative<TextCompareReport>(nearby));
    const auto& nearby_report = std::get<TextCompareReport>(nearby);
    REQUIRE(nearby_report.changes.size() == 2);
    CHECK(nearby_report.group_count == 1);
    CHECK(nearby_report.changes[0].group_id == nearby_report.changes[1].group_id);

    const std::array<std::size_t, 1> accepted_groups{nearby_report.changes.front().group_id};
    const auto grouped_preview =
        preview_text_merge("a b c d e f g", "A b c d e f G", nearby_report, {}, accepted_groups);
    REQUIRE(std::holds_alternative<TextMergePreview>(grouped_preview));
    CHECK(std::get<TextMergePreview>(grouped_preview).merged_text == "A b c d e f G");
}

TEST_CASE("Text Compare performs three-way merges and reports overlapping edits") {
    using namespace nudglet::diagnostics;
    const auto disjoint = merge_text_revisions("red blue green", "red amber green", "red blue teal");
    REQUIRE(std::holds_alternative<TextThreeWayMergeReport>(disjoint));
    const auto& disjoint_report = std::get<TextThreeWayMergeReport>(disjoint);
    CHECK(disjoint_report.conflicts.empty());
    CHECK(disjoint_report.merged_preview == "red amber teal");
    CHECK(disjoint_report.applied_local_change_count == 1);
    CHECK(disjoint_report.applied_incoming_change_count == 1);

    const auto conflict = merge_text_revisions("red blue green", "red amber green", "red azure green");
    REQUIRE(std::holds_alternative<TextThreeWayMergeReport>(conflict));
    const auto& conflict_report = std::get<TextThreeWayMergeReport>(conflict);
    REQUIRE(conflict_report.conflicts.size() == 1);
    CHECK(conflict_report.conflicts.front().original_text == "blue");
    CHECK(conflict_report.conflicts.front().local_text == "amber");
    CHECK(conflict_report.conflicts.front().incoming_text == "azure");
    CHECK(conflict_report.merged_preview == "red blue green");

    const auto contextual_conflict =
        merge_text_revisions("a b c", "x", "a z c", {TextCompareGranularity::word, 0});
    REQUIRE(std::holds_alternative<TextThreeWayMergeReport>(contextual_conflict));
    REQUIRE(std::get<TextThreeWayMergeReport>(contextual_conflict).conflicts.size() == 1);
    const auto& contextual = std::get<TextThreeWayMergeReport>(contextual_conflict).conflicts.front();
    CHECK(contextual.original_text == "a b c");
    CHECK(contextual.local_text == "x");
    CHECK(contextual.incoming_text == "a z c");

    std::string large_base;
    std::string large_incoming;
    constexpr std::array<std::size_t, 5> changed_word_indices{20, 100, 180, 260, 340};
    const std::string large_word(2'400, 'a');
    const std::string changed_word(2'400, 'b');
    for (std::size_t word_index = 0; word_index < 400U; ++word_index) {
        large_base.append(large_word);
        large_incoming.append(std::find(changed_word_indices.begin(), changed_word_indices.end(),
                                        word_index) != changed_word_indices.end()
                                  ? changed_word
                                  : large_word);
        large_base.push_back(' ');
        large_incoming.push_back(' ');
    }
    const auto oversized_conflict_report =
        merge_text_revisions(large_base, "", large_incoming, {TextCompareGranularity::word, 0});
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized_conflict_report));
    CHECK(std::get<nudglet::OperationError>(oversized_conflict_report).message.find("8 MiB") !=
          std::string::npos);

    const auto insertion_conflict = merge_text_revisions("red blue", "red new blue", "red fresh blue");
    REQUIRE(std::holds_alternative<TextThreeWayMergeReport>(insertion_conflict));
    const auto& insertion_report = std::get<TextThreeWayMergeReport>(insertion_conflict);
    REQUIRE(insertion_report.conflicts.size() == 1);
    CHECK(insertion_report.conflicts.front().original_length == 0);
    CHECK(insertion_report.merged_preview == "red blue");

    const auto identical = merge_text_revisions("red blue", "red amber", "red amber");
    REQUIRE(std::holds_alternative<TextThreeWayMergeReport>(identical));
    CHECK(std::get<TextThreeWayMergeReport>(identical).conflicts.empty());
    CHECK(std::get<TextThreeWayMergeReport>(identical).merged_preview == "red amber");
}

TEST_CASE("Text Compare validates UTF-8, resource limits, and stale previews") {
    using namespace nudglet::diagnostics;
    std::stop_source cancelled_source;
    cancelled_source.request_stop();
    TextCompareOptions cancelled_options;
    cancelled_options.cancellation = cancelled_source.get_token();
    const auto cancelled = compare_text_revisions("one two", "one three", cancelled_options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);

    const std::string invalid_utf8{"bad\xff", 4};
    const auto invalid = compare_text_revisions(invalid_utf8, "bad");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const std::string oversized(kTextCompareMaximumInputBytes + 1U, 'x');
    const auto too_large = compare_text_revisions(oversized, "x");
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_large));

    TextCompareReport empty_report;
    empty_report.original_bytes = oversized.size();
    empty_report.revision_bytes = oversized.size();
    const auto oversized_preview = preview_text_merge(oversized, oversized, empty_report, {});
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized_preview));
    CHECK(std::get<nudglet::OperationError>(oversized_preview).code ==
          nudglet::OperationErrorCode::invalid_input);

    empty_report.original_bytes = invalid_utf8.size();
    empty_report.revision_bytes = invalid_utf8.size();
    const auto invalid_utf8_preview = preview_text_merge(invalid_utf8, invalid_utf8, empty_report, {});
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid_utf8_preview));
    CHECK(std::get<nudglet::OperationError>(invalid_utf8_preview).code ==
          nudglet::OperationErrorCode::invalid_input);

    const auto unicode = compare_text_revisions("你好, café.", "你好, cafe.");
    REQUIRE(std::holds_alternative<TextCompareReport>(unicode));
    const auto& unicode_report = std::get<TextCompareReport>(unicode);
    REQUIRE(unicode_report.changes.size() == 1);
    CHECK(unicode_report.changes.front().original_offset == 8);
    CHECK(unicode_report.changes.front().original_length == 5);
    CHECK(unicode_report.changes.front().revision_length == 4);

    const auto compared = compare_text_revisions("one two", "one three");
    REQUIRE(std::holds_alternative<TextCompareReport>(compared));
    const auto stale =
        preview_text_merge("other text", "one three", std::get<TextCompareReport>(compared), {});
    REQUIRE(std::holds_alternative<nudglet::OperationError>(stale));

    std::string too_many_tokens;
    for (std::size_t index = 0; index < kTextCompareMaximumTokens / 2U + 1U; ++index) {
        too_many_tokens.append("a ");
    }
    const auto token_limit = compare_text_revisions(too_many_tokens, too_many_tokens);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(token_limit));

    std::string distant_original;
    std::string distant_revision;
    for (std::size_t index = 0; index < 1025U; ++index) {
        distant_original.append("a ");
        distant_revision.append("b ");
    }
    const auto distance_limit = compare_text_revisions(distant_original, distant_revision);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(distance_limit));
}

TEST_CASE("Text Compare reconstructs every pair of short token sequences") {
    using namespace nudglet::diagnostics;
    std::vector<std::string> samples;
    for (std::size_t length = 0; length <= 5U; ++length) {
        const auto variants = std::size_t{1} << length;
        for (std::size_t mask = 0; mask < variants; ++mask) {
            std::string sample;
            for (std::size_t index = 0; index < length; ++index) {
                sample.push_back((mask & (std::size_t{1} << index)) == 0U ? 'a' : 'b');
                sample.push_back(' ');
            }
            samples.push_back(std::move(sample));
        }
    }

    for (const auto& original : samples) {
        for (const auto& revision : samples) {
            const auto compared = compare_text_revisions(original, revision);
            REQUIRE(std::holds_alternative<TextCompareReport>(compared));
            const auto& report = std::get<TextCompareReport>(compared);
            const auto rejected = preview_text_merge(original, revision, report, {});
            REQUIRE(std::holds_alternative<TextMergePreview>(rejected));
            CHECK(std::get<TextMergePreview>(rejected).merged_text == original);
            std::vector<std::size_t> accepted_ids;
            for (const auto& change : report.changes) {
                accepted_ids.push_back(change.id);
            }
            const auto accepted = preview_text_merge(original, revision, report, accepted_ids);
            REQUIRE(std::holds_alternative<TextMergePreview>(accepted));
            CHECK(std::get<TextMergePreview>(accepted).merged_text == revision);
        }
    }
}

} // namespace

TEST_CASE("File Identity Doctor matches content and reports extension mismatches") {
    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "report.txt";
    write_bytes(file_path, "%PDF-1.7\n");

    const auto result = nudglet::diagnostics::inspect_file_identity(file_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(result));
    const auto& report = std::get<nudglet::diagnostics::FileIdentityReport>(result);
    CHECK(report.state == nudglet::diagnostics::FileIdentityState::identified);
    CHECK(report.format_name == "PDF document");
    CHECK(report.actual_extension == ".txt");
    CHECK(report.extension_mismatch);
    CHECK(report.expected_extensions == std::vector<std::string>{".pdf"});
}

TEST_CASE("File Identity Doctor accepts a valid signature with a supported extension") {
    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "photo.PNG";
    const std::string png_signature{"\x89PNG\r\n\x1a\n", 8};
    write_bytes(file_path, png_signature);

    const auto result = nudglet::diagnostics::inspect_file_identity(file_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(result));
    const auto& report = std::get<nudglet::diagnostics::FileIdentityReport>(result);
    CHECK(report.format_name == "PNG image");
    CHECK_FALSE(report.extension_mismatch);
}

TEST_CASE("File Identity Doctor distinguishes truncated, empty, and unknown files") {
    TemporaryDirectory temporary_directory;
    const auto truncated_path = temporary_directory.path() / "partial.pdf";
    const auto incomplete_header_path = temporary_directory.path() / "incomplete-header.pdf";
    const auto invalid_version_path = temporary_directory.path() / "invalid-version.pdf";
    const auto empty_path = temporary_directory.path() / "empty.bin";
    const auto unknown_path = temporary_directory.path() / "data.bin";
    write_bytes(truncated_path, "%PDF");
    write_bytes(incomplete_header_path, "%PDF-");
    write_bytes(invalid_version_path, "%PDF-x");
    write_bytes(empty_path, "");
    write_bytes(unknown_path, "not a recognized signature");

    const auto truncated = nudglet::diagnostics::inspect_file_identity(truncated_path);
    const auto incomplete_header = nudglet::diagnostics::inspect_file_identity(incomplete_header_path);
    const auto invalid_version = nudglet::diagnostics::inspect_file_identity(invalid_version_path);
    const auto empty = nudglet::diagnostics::inspect_file_identity(empty_path);
    const auto unknown = nudglet::diagnostics::inspect_file_identity(unknown_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(truncated));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(incomplete_header));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(invalid_version));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(empty));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(unknown));
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(truncated).state ==
          nudglet::diagnostics::FileIdentityState::probable_truncated_signature);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(incomplete_header).state ==
          nudglet::diagnostics::FileIdentityState::probable_truncated_signature);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(invalid_version).state ==
          nudglet::diagnostics::FileIdentityState::unknown);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(empty).state ==
          nudglet::diagnostics::FileIdentityState::empty);
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(unknown).state ==
          nudglet::diagnostics::FileIdentityState::unknown);
}

TEST_CASE("File Identity Doctor requires the RIFF container signature for WebP") {
    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "image.webp";
    std::string false_marker(8, 'x');
    false_marker += "WEBP";
    write_bytes(file_path, false_marker);

    const auto result = nudglet::diagnostics::inspect_file_identity(file_path);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::FileIdentityReport>(result));
    CHECK(std::get<nudglet::diagnostics::FileIdentityReport>(result).state ==
          nudglet::diagnostics::FileIdentityState::unknown);
}

TEST_CASE("File Identity Doctor returns an explicit error for a missing path") {
    TemporaryDirectory temporary_directory;
    const auto result =
        nudglet::diagnostics::inspect_file_identity(temporary_directory.path() / "missing.pdf");

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::not_found);
}

TEST_CASE("Drive Preflight detects Windows-invalid names and reserved devices") {
    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;

    const auto reserved = nudglet::diagnostics::validate_filename("CON.txt", options);
    const auto invalid = nudglet::diagnostics::validate_filename("bad:name.txt", options);
    const auto trailing = nudglet::diagnostics::validate_filename("trailing. ", options);

    CHECK(std::any_of(reserved.begin(), reserved.end(),
                      [](const auto& issue) { return issue.code == "reserved_windows_name"; }));
    CHECK(std::any_of(invalid.begin(), invalid.end(),
                      [](const auto& issue) { return issue.code == "invalid_windows_character"; }));
    CHECK(std::any_of(trailing.begin(), trailing.end(),
                      [](const auto& issue) { return issue.code == "trailing_dot_or_space"; }));
}

TEST_CASE("Unicode Detective finds invisible, bidi, nonbreaking, and confusable characters") {
    const std::string text = "pay"
                             "\xD0\xB0"
                             "\xE2\x80\x8B"
                             "\xC2\xA0"
                             "\xE2\x80\xAE"
                             "e\xCC\x81";

    const auto result = nudglet::diagnostics::inspect_unicode_text(text);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(result));
    const auto& report = std::get<nudglet::diagnostics::UnicodeReport>(result);
    CHECK(report.character_count == 9);
    CHECK_FALSE(report.is_nfc_normalized);
    CHECK_FALSE(report.findings_truncated);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::UnicodeFindingKind::zero_width_character &&
               finding.code_point == 0x200B && finding.byte_offset == 5 && finding.byte_length == 3 &&
               finding.character_index == 4;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::UnicodeFindingKind::default_ignorable_character &&
               finding.code_point == 0x200B && finding.byte_offset == 5;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::UnicodeFindingKind::nonbreaking_space &&
               finding.code_point == 0x00A0;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::UnicodeFindingKind::bidirectional_control &&
               finding.code_point == 0x202E;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::UnicodeFindingKind::confusable_candidate &&
               finding.code_point == 0x0430;
    }));
}

TEST_CASE("Unicode Detective identifies invisible separators and default-ignorable characters") {
    using nudglet::diagnostics::UnicodeFindingKind;

    const std::string text = "x"
                             "\xE1\xA0\x8E" // U+180E MONGOLIAN VOWEL SEPARATOR
                             "\xE2\x81\xA0" // U+2060 WORD JOINER
                             "\xE2\x81\xA3" // U+2063 INVISIBLE SEPARATOR
                             "\xEF\xBB\xBF" // U+FEFF ZERO WIDTH NO-BREAK SPACE
                             "\xEF\xB8\x8F"; // U+FE0F VARIATION SELECTOR-16

    const auto result = nudglet::diagnostics::inspect_unicode_text(text);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(result));
    const auto& report = std::get<nudglet::diagnostics::UnicodeReport>(result);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == UnicodeFindingKind::invisible_separator;
          }) == 4);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == UnicodeFindingKind::default_ignorable_character;
          }) == 5);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == UnicodeFindingKind::invisible_separator && finding.code_point == 0x2063 &&
               finding.unicode_name == "INVISIBLE SEPARATOR" && finding.byte_offset == 7 &&
               finding.character_index == 3;
    }));
    CHECK(nudglet::diagnostics::to_string(UnicodeFindingKind::invisible_separator) == "invisible_separator");
}

TEST_CASE("Unicode Detective reports Unicode line separators and keeps findings deterministic") {
    using nudglet::diagnostics::UnicodeFindingKind;
    const std::string text = "a\xE2\x80\xA8" "b"; // U+2028 LINE SEPARATOR

    const auto first_result = nudglet::diagnostics::inspect_unicode_text(text);
    const auto second_result = nudglet::diagnostics::inspect_unicode_text(text);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(first_result));
    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(second_result));
    const auto& first = std::get<nudglet::diagnostics::UnicodeReport>(first_result);
    const auto& second = std::get<nudglet::diagnostics::UnicodeReport>(second_result);
    const auto separator = std::find_if(first.findings.begin(), first.findings.end(), [](const auto& finding) {
        return finding.kind == UnicodeFindingKind::unusual_whitespace && finding.code_point == 0x2028;
    });
    REQUIRE(separator != first.findings.end());
    CHECK(separator->unicode_name == "LINE SEPARATOR");
    CHECK(separator->byte_offset == 1);
    CHECK(separator->byte_length == 3);
    REQUIRE(first.findings.size() == second.findings.size());
    for (std::size_t index = 0; index < first.findings.size(); ++index) {
        CHECK(nudglet::diagnostics::to_string(first.findings[index].kind) ==
              nudglet::diagnostics::to_string(second.findings[index].kind));
        CHECK(first.findings[index].byte_offset == second.findings[index].byte_offset);
        CHECK(first.findings[index].code_point == second.findings[index].code_point);
        CHECK(first.findings[index].unicode_name == second.findings[index].unicode_name);
    }
}

TEST_CASE("Unicode Detective accepts ordinary normalized text") {
    const auto result = nudglet::diagnostics::inspect_unicode_text("Hello, world!\n");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(result));
    const auto& report = std::get<nudglet::diagnostics::UnicodeReport>(result);
    CHECK(report.is_nfc_normalized);
    CHECK(report.is_nfkc_normalized);
    CHECK(report.finding_count == 0);
    CHECK(report.findings.empty());
}

TEST_CASE("Unicode Detective treats empty input as valid normalized UTF-8") {
    const auto result = nudglet::diagnostics::inspect_unicode_text(std::string_view{});

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(result));
    const auto& report = std::get<nudglet::diagnostics::UnicodeReport>(result);
    CHECK(report.byte_count == 0);
    CHECK(report.character_count == 0);
    CHECK(report.is_nfc_normalized);
    CHECK(report.is_nfkc_normalized);
    CHECK(report.finding_count == 0);
}

TEST_CASE("Unicode Detective does not flag canonical decomposition as a confusable") {
    const auto result = nudglet::diagnostics::inspect_unicode_text("\xC3\xA9");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(result));
    const auto& report = std::get<nudglet::diagnostics::UnicodeReport>(result);
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::UnicodeFindingKind::confusable_candidate;
    }));
}

TEST_CASE("Unicode Detective distinguishes canonical and compatibility normalization") {
    const auto result = nudglet::diagnostics::inspect_unicode_text("\xEF\xBC\xA1");

    REQUIRE(std::holds_alternative<nudglet::diagnostics::UnicodeReport>(result));
    const auto& report = std::get<nudglet::diagnostics::UnicodeReport>(result);
    CHECK(report.is_nfc_normalized);
    CHECK_FALSE(report.is_nfkc_normalized);
}

TEST_CASE("Unicode Detective rejects invalid UTF-8 and input over its size limit") {
    const auto invalid_utf8 = nudglet::diagnostics::inspect_unicode_text("\xC3\x28");
    const auto oversized = nudglet::diagnostics::inspect_unicode_text(std::string((1U << 20U) + 1U, 'x'));

    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid_utf8));
    CHECK(std::get<nudglet::OperationError>(invalid_utf8).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<nudglet::OperationError>(invalid_utf8).message.find("byte offset 0") != std::string::npos);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized));
    CHECK(std::get<nudglet::OperationError>(oversized).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Unicode Detective reports the byte offset of malformed UTF-8 after valid text") {
    const auto invalid_utf8 = nudglet::diagnostics::inspect_unicode_text("ok\xE2\x28");

    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid_utf8));
    const auto& error = std::get<nudglet::OperationError>(invalid_utf8);
    CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    CHECK(error.message.find("byte offset 2") != std::string::npos);
}

TEST_CASE("Unicode Detective reads exactly one bounded input source") {
    using nudglet::diagnostics::read_unicode_input;
    using nudglet::diagnostics::UnicodeInputRequest;

    std::istringstream unused_stdin;
    const auto argument =
        read_unicode_input(UnicodeInputRequest{std::string("argument"), std::nullopt, false}, unused_stdin);
    REQUIRE(std::holds_alternative<std::string>(argument));
    CHECK(std::get<std::string>(argument) == "argument");

    std::istringstream stdin_text("stdin text");
    const auto standard_input =
        read_unicode_input(UnicodeInputRequest{std::nullopt, std::nullopt, true}, stdin_text);
    REQUIRE(std::holds_alternative<std::string>(standard_input));
    CHECK(std::get<std::string>(standard_input) == "stdin text");

    TemporaryDirectory temporary_directory;
    const auto file_path = temporary_directory.path() / "text.txt";
    write_bytes(file_path, "file text");
    const auto file = read_unicode_input(UnicodeInputRequest{std::nullopt, file_path, false}, unused_stdin);
    REQUIRE(std::holds_alternative<std::string>(file));
    CHECK(std::get<std::string>(file) == "file text");

    const auto no_source = read_unicode_input(UnicodeInputRequest{}, unused_stdin);
    const auto multiple_sources =
        read_unicode_input(UnicodeInputRequest{std::string("argument"), file_path, true}, unused_stdin);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(no_source));
    REQUIRE(std::holds_alternative<nudglet::OperationError>(multiple_sources));
    CHECK(std::get<nudglet::OperationError>(no_source).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<nudglet::OperationError>(multiple_sources).code ==
          nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Unicode Detective reports input source failures and enforces its byte limit") {
    using nudglet::diagnostics::kUnicodeDetectiveMaximumInputBytes;
    using nudglet::diagnostics::read_unicode_input;
    using nudglet::diagnostics::UnicodeInputRequest;

    std::istringstream unused_stdin;
    TemporaryDirectory temporary_directory;
    const auto missing_file = read_unicode_input(
        UnicodeInputRequest{std::nullopt, temporary_directory.path() / "missing.txt", false}, unused_stdin);
    const auto directory = read_unicode_input(
        UnicodeInputRequest{std::nullopt, temporary_directory.path(), false}, unused_stdin);
    const auto oversized_argument = read_unicode_input(
        UnicodeInputRequest{std::string(kUnicodeDetectiveMaximumInputBytes + 1U, 'x'), std::nullopt, false},
        unused_stdin);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(missing_file));
    REQUIRE(std::holds_alternative<nudglet::OperationError>(directory));
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized_argument));
    CHECK(std::get<nudglet::OperationError>(missing_file).code == nudglet::OperationErrorCode::not_found);
    CHECK(std::get<nudglet::OperationError>(directory).code == nudglet::OperationErrorCode::invalid_input);
    CHECK(std::get<nudglet::OperationError>(oversized_argument).code ==
          nudglet::OperationErrorCode::invalid_input);

    std::istringstream oversized_stdin(std::string(kUnicodeDetectiveMaximumInputBytes + 1U, 'x'));
    const auto oversized_stream =
        read_unicode_input(UnicodeInputRequest{std::nullopt, std::nullopt, true}, oversized_stdin);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized_stream));
    CHECK(std::get<nudglet::OperationError>(oversized_stream).code ==
          nudglet::OperationErrorCode::invalid_input);

    std::istringstream failed_stdin("text");
    failed_stdin.setstate(std::ios::badbit);
    const auto failed_stream =
        read_unicode_input(UnicodeInputRequest{std::nullopt, std::nullopt, true}, failed_stdin);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(failed_stream));
    CHECK(std::get<nudglet::OperationError>(failed_stream).code == nudglet::OperationErrorCode::io_error);
}

TEST_CASE("Drive Preflight scans a directory and applies configured FAT32 size limits") {
    TemporaryDirectory temporary_directory;
    const auto nested_directory = temporary_directory.path() / "nested";
    std::filesystem::create_directories(nested_directory);
    write_bytes(nested_directory / "small.bin", "1234");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::fat32;
    options.max_file_size = 3;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.files_scanned == 1);
    CHECK(report.directories_scanned == 1);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(),
                      [](const auto& issue) { return issue.code == "fat32_file_too_large"; }));
}

TEST_CASE("Drive Preflight reports source filesystem evidence without guessing destination features") {
    TemporaryDirectory temporary_directory;
    write_bytes(temporary_directory.path() / "payload.txt", "small payload");

    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), {});

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.source_filesystem.features.size() <= 16U);
    CHECK(std::any_of(report.source_filesystem.features.begin(), report.source_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "destination_volume_features" &&
                                 feature.state == nudglet::diagnostics::DriveFeatureState::unknown;
                      }));
    CHECK(std::any_of(report.source_filesystem.features.begin(), report.source_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "source_case_sensitivity" &&
                                 feature.state == nudglet::diagnostics::DriveFeatureState::unknown;
                      }));
    CHECK(report.source_filesystem.filesystem_type_known ==
          !report.source_filesystem.filesystem_type.empty());
    CHECK_FALSE(report.destination_path_selected);
    CHECK(std::any_of(report.destination_filesystem.features.begin(), report.destination_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "destination_volume" &&
                                 feature.state == nudglet::diagnostics::DriveFeatureState::unknown;
                      }));
}

TEST_CASE("Drive Preflight reads bounded evidence from an explicitly selected destination directory") {
    TemporaryDirectory source_directory;
    TemporaryDirectory destination_directory;
    write_bytes(source_directory.path() / "payload.txt", "small payload");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.destination_path = destination_directory.path();
    const auto result = nudglet::diagnostics::preflight_directory(source_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.destination_path_selected);
    CHECK(std::any_of(report.destination_filesystem.features.begin(), report.destination_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "destination_volume" &&
                                 feature.state == nudglet::diagnostics::DriveFeatureState::present;
                      }));
    CHECK(report.destination_filesystem.filesystem_type_known ==
          !report.destination_filesystem.filesystem_type.empty());
    CHECK(std::any_of(report.destination_filesystem.features.begin(), report.destination_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "destination_read_only" &&
                                 feature.state != nudglet::diagnostics::DriveFeatureState::unknown;
                      }));
    const auto case_mode = std::find_if(
        report.destination_filesystem.features.begin(), report.destination_filesystem.features.end(),
        [](const auto& feature) {
            return feature.name == nudglet::diagnostics::kDrivePreflightDestinationActiveCaseSensitiveDirectory;
        });
    REQUIRE(case_mode != report.destination_filesystem.features.end());
    CHECK_FALSE(case_mode->detail.empty());
#if !defined(_WIN32)
    CHECK(case_mode->state == nudglet::diagnostics::DriveFeatureState::unknown);
    CHECK(case_mode->detail.find("FileCaseSensitiveInfo") != std::string::npos);
#else
    CHECK((case_mode->state == nudglet::diagnostics::DriveFeatureState::present ||
           case_mode->state == nudglet::diagnostics::DriveFeatureState::absent ||
           case_mode->state == nudglet::diagnostics::DriveFeatureState::unknown ||
           case_mode->state == nudglet::diagnostics::DriveFeatureState::unsupported));
#endif
}

TEST_CASE("Drive Preflight keeps destination volume facts unknown for a missing destination") {
    TemporaryDirectory source_directory;
    write_bytes(source_directory.path() / "payload.txt", "small payload");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.destination_path = source_directory.path() / "does-not-exist";
    const auto result = nudglet::diagnostics::preflight_directory(source_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.destination_path_selected);
    CHECK_FALSE(report.destination_filesystem.filesystem_type_known);
    CHECK(report.scan_incomplete);
    CHECK(std::any_of(report.destination_filesystem.features.begin(), report.destination_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "destination_volume" &&
                                 feature.state == nudglet::diagnostics::DriveFeatureState::unknown;
                      }));
}

TEST_CASE("Drive Preflight does not follow a symbolic-link destination directory") {
    TemporaryDirectory source_directory;
    TemporaryDirectory destination_directory;
    write_bytes(source_directory.path() / "payload.txt", "small payload");
    const auto destination_link = source_directory.path() / "destination-link";
    std::error_code symlink_error;
    std::filesystem::create_directory_symlink(destination_directory.path(), destination_link, symlink_error);
    if (symlink_error) {
        SKIP("The host does not allow creating directory symlinks for this test.");
    }

    nudglet::diagnostics::DrivePreflightOptions options;
    options.destination_path = destination_link;
    const auto result = nudglet::diagnostics::preflight_directory(source_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.destination_path_selected);
    CHECK_FALSE(report.destination_filesystem.filesystem_type_known);
    CHECK(std::any_of(report.destination_filesystem.features.begin(), report.destination_filesystem.features.end(),
                      [](const auto& feature) {
                          return feature.name == "destination_volume" &&
                                 feature.state == nudglet::diagnostics::DriveFeatureState::unknown;
                      }));
}

#if defined(__linux__)
TEST_CASE("Drive Preflight warns when a POSIX extended ACL may not survive a Windows copy") {
    TemporaryDirectory temporary_directory;
    const auto file = temporary_directory.path() / "restricted.txt";
    write_bytes(file, "private payload");

    struct AclEntry {
        std::uint16_t tag;
        std::uint16_t permissions;
        std::uint32_t id;
    };
    static_assert(sizeof(AclEntry) == 8U);
    constexpr std::uint32_t undefined_id = 0xFFFFFFFFU;
    constexpr auto to_little_endian_16 = [](std::uint16_t value) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return static_cast<std::uint16_t>((value >> 8U) | (value << 8U));
#else
        return value;
#endif
    };
    constexpr auto to_little_endian_32 = [](std::uint32_t value) {
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
        return ((value & 0x000000FFU) << 24U) | ((value & 0x0000FF00U) << 8U) |
               ((value & 0x00FF0000U) >> 8U) | ((value & 0xFF000000U) >> 24U);
#else
        return value;
#endif
    };
    const std::uint32_t version = to_little_endian_32(2U);
    const std::uint32_t named_user = static_cast<std::uint32_t>(::getuid() == 0U ? 65534U : 0U);
    const std::array<AclEntry, 5U> entries{{
        {to_little_endian_16(0x01U), to_little_endian_16(6U), to_little_endian_32(undefined_id)},
        {to_little_endian_16(0x02U), to_little_endian_16(4U), to_little_endian_32(named_user)},
        {to_little_endian_16(0x04U), to_little_endian_16(4U), to_little_endian_32(undefined_id)},
        {to_little_endian_16(0x10U), to_little_endian_16(4U), to_little_endian_32(undefined_id)},
        {to_little_endian_16(0x20U), to_little_endian_16(0U), to_little_endian_32(undefined_id)},
    }};
    std::array<std::uint8_t, sizeof(version) + sizeof(entries)> acl_bytes{};
    std::memcpy(acl_bytes.data(), &version, sizeof(version));
    std::memcpy(acl_bytes.data() + sizeof(version), entries.data(), sizeof(entries));
    if (::setxattr(file.c_str(), "system.posix_acl_access", acl_bytes.data(), acl_bytes.size(), 0) != 0) {
        SKIP("The temporary filesystem does not allow setting an extended POSIX ACL.");
    }

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(), [](const auto& issue) {
        return issue.code == "acl_not_preserved";
    }));
}
#endif

TEST_CASE("Drive Preflight validates relative path limits") {
    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    options.max_path_length = 4;

    const auto issues = nudglet::diagnostics::validate_filename("folder/file.txt", options);

    CHECK(std::any_of(issues.begin(), issues.end(),
                      [](const auto& issue) { return issue.code == "path_too_long"; }));
}

TEST_CASE("Drive Preflight counts supplementary Unicode characters as two Windows path units") {
    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    options.max_component_length = 5;
    const auto filename = std::filesystem::path(u8"\U0001F680.txt");

    const auto issues = nudglet::diagnostics::validate_filename(filename, options);

    CHECK(std::any_of(issues.begin(), issues.end(),
                      [](const auto& issue) { return issue.code == "filename_too_long"; }));
}

TEST_CASE("Drive Preflight reports case collisions on case-sensitive source filesystems") {
    TemporaryDirectory temporary_directory;
    const auto lower_path = temporary_directory.path() / "report.txt";
    const auto upper_path = temporary_directory.path() / "REPORT.txt";
    write_bytes(lower_path, "one");
    if (std::filesystem::exists(upper_path)) {
        SKIP("The source filesystem is case-insensitive and cannot represent both names.");
    }
    write_bytes(upper_path, "two");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(),
                      [](const auto& issue) { return issue.code == "case_or_name_alias_collision"; }));
}

TEST_CASE("Drive Preflight bounds the memory used to track collision candidates") {
    TemporaryDirectory temporary_directory;
    write_bytes(temporary_directory.path() / "first.txt", "one");
    write_bytes(temporary_directory.path() / "second.txt", "two");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::windows;
    options.max_collision_entries = 1;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.collision_checks_truncated);
    CHECK(std::any_of(report.limitations.begin(), report.limitations.end(), [](const auto& limitation) {
        return limitation.find("Unicode normalization and case-fold collision checking stopped") !=
               std::string::npos;
    }));
}

TEST_CASE("Drive Preflight bounds traversal and reports incomplete coverage") {
    TemporaryDirectory temporary_directory;
    write_bytes(temporary_directory.path() / "first.txt", "one");
    write_bytes(temporary_directory.path() / "second.txt", "two");

    nudglet::diagnostics::DrivePreflightOptions options;
    options.max_entries = 1U;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(report.entries_scanned == 1U);
    CHECK(report.scan_incomplete);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(), [](const auto& issue) {
        return issue.code == "entry_limit_reached" && issue.severity == nudglet::diagnostics::IssueSeverity::warning;
    }));
}

TEST_CASE("Drive Preflight rejects a symlink root instead of following it") {
    TemporaryDirectory temporary_directory;
    const auto target = temporary_directory.path() / "target";
    std::filesystem::create_directories(target);
    const auto link = temporary_directory.path() / "link";
    std::error_code ec;
    std::filesystem::create_directory_symlink(target, link, ec);
    if (ec) {
        SKIP("The host does not allow creating directory symlinks for this test.");
    }

    const auto result = nudglet::diagnostics::preflight_directory(link, {});
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::invalid_input);
}

TEST_CASE("Drive Preflight detects FAT32 metadata relationships and permissions") {
    TemporaryDirectory temporary_directory;
    const auto source = temporary_directory.path() / "tool.sh";
    write_bytes(source, "#!/bin/sh\n");
    std::error_code ec;
    std::filesystem::create_hard_link(source, temporary_directory.path() / "tool-copy.sh", ec);
    if (ec) {
        SKIP("The host filesystem does not permit creating hard links for this test.");
    }
#if !defined(_WIN32)
    std::filesystem::permissions(source,
                                 std::filesystem::perms::owner_read | std::filesystem::perms::owner_write |
                                     std::filesystem::perms::owner_exec,
                                 std::filesystem::perm_options::replace, ec);
    if (ec) {
        SKIP("The host filesystem does not permit setting POSIX permission bits for this test.");
    }
#endif

    nudglet::diagnostics::DrivePreflightOptions options;
    options.target = nudglet::diagnostics::DriveTarget::fat32;
    const auto result = nudglet::diagnostics::preflight_directory(temporary_directory.path(), options);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::DrivePreflightReport>(result));
    const auto& report = std::get<nudglet::diagnostics::DrivePreflightReport>(result);
    CHECK(std::any_of(report.issues.begin(), report.issues.end(), [](const auto& issue) {
        return issue.code == "hard_links_not_preserved";
    }));
#if !defined(_WIN32)
    CHECK(std::any_of(report.issues.begin(), report.issues.end(), [](const auto& issue) {
        return issue.code == "permissions_not_preserved";
    }));
#endif
}

TEST_CASE("Drive Preflight honors cancellation before enumerating the directory") {
    TemporaryDirectory temporary_directory;
    std::stop_source cancellation;
    cancellation.request_stop();

    const auto result =
        nudglet::diagnostics::preflight_directory(temporary_directory.path(), {}, cancellation.get_token());

    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    CHECK(std::get<nudglet::OperationError>(result).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Markdown Repair previews conservative heading and unmatched-fence fixes") {
    const std::string markdown = "#Title\n\n```cpp\n# left untouched in code\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "# Title\n\n```cpp\n# left untouched in code\n```\n");
    CHECK(report.repair_count == 2U);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::heading_inconsistency &&
               finding.repaired;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::broken_code_fence &&
               finding.repaired;
    }));
}

TEST_CASE("Markdown Asset Auditor finds broken targets, missing anchors, duplicates, and unused images") {
    TemporaryDirectory project;
    std::filesystem::create_directories(project.path() / "images");
    write_bytes(project.path() / "guide.md", "![missing](images/missing.png)\n"
                                             "[broken](not-there.md)\n"
                                             "[anchor](target.md#missing-heading)\n"
                                             "[same](target.md#real-heading) [same](target.md#real-heading)\n"
                                             "![used](images/used.svg)\n"
                                             "[repeat]: target.md\n"
                                             "[repeat]: other.md\n");
    write_bytes(project.path() / "target.md", "# Real Heading\n");
    write_bytes(project.path() / "images" / "used.svg", "<svg></svg>");
    write_bytes(project.path() / "images" / "unused.png", "png");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.markdown_files_scanned == 2U);
    CHECK(report.image_assets_scanned == 2U);
    CHECK(report.references_scanned == 6U);
    const auto has_finding = [&](nudglet::diagnostics::MarkdownAssetFindingKind kind,
                                 std::string_view target_piece) {
        return std::any_of(report.findings.begin(), report.findings.end(), [&](const auto& finding) {
            return finding.kind == kind && finding.target.find(target_piece) != std::string::npos;
        });
    };
    CHECK(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::missing_image, "missing.png"));
    CHECK(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::broken_relative_link, "not-there.md"));
    CHECK(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::missing_anchor, "missing-heading"));
    CHECK(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::duplicate_reference, "target.md"));
    CHECK(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::duplicate_reference, "repeat"));
    CHECK(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::unused_asset, "unused.png"));
    CHECK_FALSE(has_finding(nudglet::diagnostics::MarkdownAssetFindingKind::unused_asset, "used.svg"));
}

TEST_CASE("Markdown Asset Auditor resolves reference links and ignores code and comments") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "---\n[front matter](missing-front-matter.md)\n---\n"
                                             "[chapter][destination]\n"
                                             "[destination]: target.md#the-section\n"
                                             "`[ignored](missing-inline.md)`\n"
                                             "`inline code starts\n"
                                             "[ignored](missing-multiline.md)\n"
                                             "and ends here`\n"
                                             "<!-- [also ignored](missing-comment.md) -->\n"
                                             "```md\n[ignored](missing-fence.md)\n```\n"
                                             "[title](target.md \"display (title)\")\n"
                                             "<a href=\"target.md#html-id\">HTML link</a>\n");
    write_bytes(project.path() / "target.md", "## The `Section`\n<a id='html-id'></a>\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 3U);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Asset Auditor parses multiline links, reference labels, and HTML tags") {
    TemporaryDirectory project;
    std::filesystem::create_directories(project.path() / "images");
    write_bytes(project.path() / "index.md", "[wrapped\n"
                                             "label](\n"
                                             "target.md#chapter\n"
                                             "\"display title\")\n"
                                             "[Ä label][Ref]\n"
                                             "[ref]: target.md#unicode\n"
                                             "<a\n"
                                             " href=\"target.md#html-id\"\n"
                                             ">HTML link</a>\n"
                                             "<img\n"
                                             " src=\"images/logo.svg\"\n"
                                             ">\n");
    write_bytes(project.path() / "target.md", "# Chapter {#unicode}\n<a id=\"html-id\"></a>\n");
    write_bytes(project.path() / "images" / "logo.svg", "<svg></svg>");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 4U);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Asset Auditor normalizes linked headings and continued reference definitions") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "[chapter](target.md#chapter)\n"
                                             "[unicode](target.md#stra%C3%9Fe)\n"
                                             "[continued][continued]\n"
                                             "[continued]:\n"
                                             "  target.md#continued\n"
                                             "\\\\[escaped](target.md#escaped)\n");
    write_bytes(project.path() / "target.md", "# [Chapter](chapter-page.md)\n"
                                              "# Straße\n"
                                              "# Continued\n"
                                              "# Escaped\n");
    write_bytes(project.path() / "chapter-page.md", "# Chapter page\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 5U);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Asset Auditor preserves autolinks and code in heading anchors") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "[autolink](target.md#httpsexamplecom)\n"
                                             "[code](target.md#labelmissingmd)\n"
                                             "[less than](target.md#count-5-intro)\n"
                                             "[continued][continued]\n"
                                             "[continued]:\n"
                                             "  target.md#continued\n"
                                             "[quiet]:\n"
                                             "  [icon](orphan.png)\n"
                                             "\\\\![asset](missing-image)\n"
                                             "\\![link](missing-link)\n");
    write_bytes(project.path() / "target.md", "# <https://example.com>\n"
                                              "# `[label](missing.md)`\n"
                                              "# Count < 5 <em>intro</em>\n"
                                              "# Continued\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 6U);
    REQUIRE(report.findings.size() == 2U);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownAssetFindingKind::missing_image &&
               finding.target == "missing-image";
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownAssetFindingKind::broken_relative_link &&
               finding.target == "missing-link";
    }));
}

TEST_CASE("Markdown Asset Auditor respects mixed code span delimiters in headings") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "[code heading](target.md#outer-literal-linkmissingmd)\n");
    write_bytes(project.path() / "target.md", "# `outer ``literal` ``[link](missing.md)``\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 1U);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Asset Auditor handles long runs of unmatched link delimiters linearly") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", std::string(60'000U, '['));

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 0U);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Asset Auditor does not let comment markers in code hide following links") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "```text\n"
                                             "<!-- marker inside a code fence\n"
                                             "```\n"
                                             "[after fence](missing-after-fence.md)\n"
                                             "`<!-- marker inside an inline code span -->` "
                                             "[after inline](missing-after-inline.md)\n"
                                             "<!-- an actual comment\n"
                                             "[ignored](missing-comment.md)\n"
                                             "-->\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.references_scanned == 2U);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownAssetFindingKind::broken_relative_link &&
               finding.target == "missing-after-fence.md";
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownAssetFindingKind::broken_relative_link &&
               finding.target == "missing-after-inline.md";
    }));
    CHECK_FALSE(std::any_of(report.findings.begin(), report.findings.end(),
                            [](const auto& finding) { return finding.target == "missing-comment.md"; }));
}

TEST_CASE("Markdown Asset Auditor detects case mismatches and percent-encoded paths") {
    TemporaryDirectory project;
    std::filesystem::create_directories(project.path() / "Images");
    write_bytes(project.path() / "index.md", "![logo](images/logo.png)\n"
                                             "[page](Docs%20Page.md#chapter)\n");
    write_bytes(project.path() / "Images" / "Logo.PNG", "image");
    write_bytes(project.path() / "Docs Page.md", "# Chapter\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().kind == nudglet::diagnostics::MarkdownAssetFindingKind::path_case_mismatch);
    CHECK(report.findings.front().target == "images/logo.png");
}

TEST_CASE("Markdown Asset Auditor enforces resource limits and cancellation") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "[first](a.md) [second](b.md)\n");
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled =
        nudglet::diagnostics::audit_markdown_project(project.path(), {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);

    const nudglet::diagnostics::MarkdownAssetAuditOptions invalid_limits{.maximum_findings = 0U};
    const auto invalid = nudglet::diagnostics::audit_markdown_project(project.path(), invalid_limits);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const nudglet::diagnostics::MarkdownAssetAuditOptions reference_limit{.maximum_references = 1U};
    const auto limited = nudglet::diagnostics::audit_markdown_project(project.path(), reference_limit);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(limited));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(limited);
    CHECK(report.references_scanned == 1U);
    CHECK(report.references_truncated);
    CHECK_FALSE(report.limitations.empty());

    write_bytes(project.path() / "index.md", "[first](a.md)\n[second](b.md)\n");
    const nudglet::diagnostics::MarkdownAssetAuditOptions line_limit{.maximum_lines = 1U};
    const auto limited_lines = nudglet::diagnostics::audit_markdown_project(project.path(), line_limit);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(limited_lines));
    const auto& line_report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(limited_lines);
    CHECK(line_report.references_scanned == 1U);
    CHECK(std::any_of(
        line_report.limitations.begin(), line_report.limitations.end(),
        [](const auto& limitation) { return limitation.find("total line limit") != std::string::npos; }));
}

TEST_CASE("Markdown Asset Auditor avoids missing-anchor claims for truncated target files") {
    TemporaryDirectory project;
    write_bytes(project.path() / "a-link.md", "[later section](z-target.md#later-section)\n");
    write_bytes(project.path() / "z-target.md", "# Visible section\n# Later section\n");
    const nudglet::diagnostics::MarkdownAssetAuditOptions line_limit{.maximum_lines = 2U};

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path(), line_limit);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK_FALSE(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownAssetFindingKind::missing_anchor;
    }));
    CHECK(std::any_of(report.limitations.begin(), report.limitations.end(), [](const auto& limitation) {
        return limitation.find("anchor could not be checked") != std::string::npos &&
               limitation.find("z-target.md") != std::string::npos;
    }));
}

TEST_CASE("Markdown Asset Auditor reports invalid UTF-8 as an incomplete scan") {
    TemporaryDirectory project;
    write_bytes(project.path() / "valid.md", "# Valid\n");
    const std::string invalid_utf8(1U, static_cast<char>(0xFF));
    write_bytes(project.path() / "invalid.md", invalid_utf8);

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    CHECK(report.markdown_files_scanned == 1U);
    CHECK(std::any_of(report.limitations.begin(), report.limitations.end(), [](const auto& limitation) {
        return limitation.find("not valid UTF-8") != std::string::npos;
    }));
}

TEST_CASE("Markdown Asset Auditor does not treat an unclosed front matter marker as metadata") {
    TemporaryDirectory project;
    write_bytes(project.path() / "index.md", "---\n[broken](missing.md)\n");

    const auto result = nudglet::diagnostics::audit_markdown_project(project.path());

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownAssetAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownAssetAuditReport>(result);
    REQUIRE(report.findings.size() == 1U);
    CHECK(report.findings.front().kind ==
          nudglet::diagnostics::MarkdownAssetFindingKind::broken_relative_link);
}

TEST_CASE("Markdown Repair normalizes malformed table separators and pads short rows") {
    const std::string markdown = "| Name | Age |\n| :-- | --- |\n| Ada |\n| Grace | 40 | extra |\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "| Name | Age |\n| :--- | --- |\n| Ada |  |\n| Grace | 40 | extra |\n");
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::MarkdownFindingKind::malformed_table;
          }) == 3);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::malformed_table &&
               !finding.repaired && finding.explanation.find("extra content") != std::string::npos;
    }));
}

TEST_CASE("Markdown Repair preserves escaped pipes at the end of a short table row") {
    const std::string markdown = "| First | Second |\n| --- | --- |\n| literal \\|\n| slash \\\\|\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "| First | Second |\n| --- | --- |\n| literal \\| |\n| slash \\\\ |  |\n");
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::MarkdownFindingKind::malformed_table &&
                     finding.repaired;
          }) == 2);
}

TEST_CASE("Markdown Repair validates front matter without discarding fields") {
    const std::string markdown = "---\ntitle: First\ntitle: Second\nbroken field\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown + "---\n");
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::MarkdownFindingKind::invalid_front_matter;
          }) >= 3);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::invalid_front_matter &&
               !finding.repaired && finding.explanation.find("duplicated") != std::string::npos;
    }));
}

TEST_CASE("Markdown Repair expands list tabs and preserves Markdown hard breaks") {
    const std::string markdown = "\t- item   \ntext  \n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "    - item  \ntext  \n");
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::list_indentation &&
               finding.repaired;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::formatting_artifact &&
               finding.repaired;
    }));
}

TEST_CASE("Markdown Repair reports skipped headings and suspicious escapes outside code") {
    const std::string markdown = "# First\n### Third\nA \\q escape.\n`A \\q literal`\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::MarkdownFindingKind::heading_inconsistency;
          }) == 1);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::MarkdownFindingKind::escaping;
          }) == 1);
}

TEST_CASE("Markdown Repair collapses redundant blank lines and bounds finding storage") {
    const auto blank_result = nudglet::diagnostics::repair_markdown("first\n\n\n\nsecond\n");
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(blank_result));
    const auto& blank_report = std::get<nudglet::diagnostics::MarkdownRepairReport>(blank_result);
    CHECK(blank_report.repaired_text == "first\n\n\nsecond\n");
    CHECK(blank_report.repair_count == 1U);

    std::string many_escapes;
    many_escapes.reserve(40'000U);
    for (std::size_t index = 0; index < nudglet::diagnostics::kMarkdownRepairMaximumFindings + 1U; ++index) {
        many_escapes += "\\q ";
    }
    const auto bounded_result = nudglet::diagnostics::repair_markdown(many_escapes);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(bounded_result));
    const auto& bounded_report = std::get<nudglet::diagnostics::MarkdownRepairReport>(bounded_result);
    CHECK(bounded_report.findings.size() == nudglet::diagnostics::kMarkdownRepairMaximumFindings);
    CHECK(bounded_report.findings_truncated);
}

TEST_CASE("Markdown Repair leaves multiline inline code spans intact") {
    const std::string markdown = "`open\\q\n\nliteral  \nclose`  \n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown);
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::escaping ||
               finding.kind == nudglet::diagnostics::MarkdownFindingKind::formatting_artifact;
    }));
}

TEST_CASE("Markdown Repair treats an unmatched inline backtick as literal text") {
    const std::string markdown = "`unfinished \\q \n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "`unfinished \\q\n");
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::escaping;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::formatting_artifact &&
               finding.repaired;
    }));
}

TEST_CASE("Markdown Repair leaves indented code examples byte-for-byte unchanged") {
    const std::string markdown = "    | First | Second |\n    | -- | - |\n    #Title   \n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Repair rejects invalid backtick fence info without wrapping following text") {
    const std::string markdown = "```lang`invalid\nordinary prose   \n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == "```lang`invalid\nordinary prose  \n");
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::broken_code_fence;
    }));
}

TEST_CASE("Markdown Repair protects blockquoted code fences and preserves their prefix on repair") {
    const std::string closed = "> ```cpp\n> code  \n> ```\nprose   \n";
    const auto closed_result = nudglet::diagnostics::repair_markdown(closed);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(closed_result));
    CHECK(std::get<nudglet::diagnostics::MarkdownRepairReport>(closed_result).repaired_text ==
          "> ```cpp\n> code  \n> ```\nprose  \n");

    const std::string unclosed = "> ~~~js\n> code  \n";
    const auto unclosed_result = nudglet::diagnostics::repair_markdown(unclosed);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(unclosed_result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(unclosed_result);
    CHECK(report.repaired_text == "> ~~~js\n> code  \n> ~~~\n");
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::broken_code_fence &&
               finding.repaired;
    }));
}

TEST_CASE("Markdown Repair duplicate front-matter checks scale with many unique keys") {
    std::string markdown = "---\n";
    for (std::size_t key = 0; key < 5'000U; ++key) {
        markdown += "key" + std::to_string(key) + ": value\n";
    }
    markdown += "---\nbody\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.findings.empty());
    CHECK(report.repaired_text == markdown);
}

TEST_CASE("Markdown Repair does not treat nested YAML keys as duplicate top-level keys") {
    const std::string markdown = "---\ntitle: page\nnested:\n  title: nested value\n---\nbody\n";
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown);
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::MarkdownFindingKind::invalid_front_matter &&
               finding.explanation.find("duplicated") != std::string::npos;
    }));
}

TEST_CASE("Markdown Repair scans separator-like table rows without rescanning each suffix") {
    std::string markdown;
    for (std::size_t row = 0; row < 6'000U; ++row) {
        markdown += "| --- |\n";
    }
    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(result));
    const auto& report = std::get<nudglet::diagnostics::MarkdownRepairReport>(result);
    CHECK(report.repaired_text == markdown);
    CHECK(report.findings.empty());
}

TEST_CASE("Markdown Repair caps table padding expansion before building a huge preview") {
    std::string markdown;
    for (std::size_t cell = 0; cell < 256U; ++cell) {
        markdown += "| column";
    }
    markdown += "|\n";
    for (std::size_t cell = 0; cell < 256U; ++cell) {
        markdown += "| ---";
    }
    markdown += "|\n";
    for (std::size_t row = 0; row < 6'000U; ++row) {
        markdown += "|\n";
    }
    REQUIRE(markdown.size() < nudglet::diagnostics::kMarkdownRepairMaximumInputBytes);

    const auto result = nudglet::diagnostics::repair_markdown(markdown);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(result));
    const auto& error = std::get<nudglet::OperationError>(result);
    CHECK(error.code == nudglet::OperationErrorCode::invalid_input);
    CHECK(error.message.find("4 MiB output limit") != std::string::npos);
}

TEST_CASE("Markdown Repair lint-only mode is non-mutating and input limits are enforced") {
    const std::string markdown = "###Title\n";
    const auto lint_result = nudglet::diagnostics::repair_markdown(
        markdown, nudglet::diagnostics::MarkdownRepairOptions{.apply_repairs = false});
    REQUIRE(std::holds_alternative<nudglet::diagnostics::MarkdownRepairReport>(lint_result));
    const auto& lint_report = std::get<nudglet::diagnostics::MarkdownRepairReport>(lint_result);
    CHECK(lint_report.repaired_text == markdown);
    CHECK(lint_report.repair_count == 0U);
    CHECK_FALSE(lint_report.findings.front().repaired);

    const std::string invalid_utf8{"\xF0\x28\x8C\x28", 4U};
    CHECK(
        std::holds_alternative<nudglet::OperationError>(nudglet::diagnostics::repair_markdown(invalid_utf8)));
    const std::string oversized(nudglet::diagnostics::kMarkdownRepairMaximumInputBytes + 1U, 'x');
    CHECK(std::holds_alternative<nudglet::OperationError>(nudglet::diagnostics::repair_markdown(oversized)));
    const std::string too_many_lines(nudglet::diagnostics::kMarkdownRepairMaximumLines + 1U, '\n');
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::diagnostics::repair_markdown(too_many_lines)));
    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = nudglet::diagnostics::repair_markdown(markdown, {}, cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Citation Auditor validates DOI names using prefix and suffix structure") {
    using nudglet::diagnostics::is_valid_doi;

    CHECK(is_valid_doi("10.1000/xyz123"));
    CHECK(is_valid_doi("doi:10.12345/Some.Suffix"));
    CHECK(is_valid_doi("https://doi.org/10.12345/Unicode-\u6771\u4EAC"));
    CHECK(is_valid_doi("10.1234/ends-with-period."));
    CHECK_FALSE(is_valid_doi("10./missing-registrant"));
    CHECK_FALSE(is_valid_doi("10.1234/"));
    CHECK_FALSE(is_valid_doi("11.1234/not-a-doi"));
    CHECK_FALSE(is_valid_doi("10.1234/contains whitespace"));
    CHECK_FALSE(is_valid_doi("10.1234/invalid-\xFF"));
}

TEST_CASE("Citation Auditor matches author-year references and validates DOI structure") {
    const std::string document =
        "The result was replicated (Smith, 2020). Jones (2021) confirmed the finding.\n\n"
        "References\n"
        "Smith, J. (2020). A useful title. Journal of Tests. https://doi.org/10.1000/AbC.\n"
        "Jones, A. (2021). Another useful title. Test Review.\n";

    const auto result = nudglet::diagnostics::audit_citations(document);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::CitationAuditReport>(result);
    CHECK(report.input_bytes == document.size());
    CHECK(report.citation_count == 2U);
    CHECK(report.reference_count == 2U);
    CHECK(report.doi_count == 1U);
    CHECK(report.citation_style == nudglet::diagnostics::CitationStyle::author_year);
    CHECK(report.findings.empty());
    REQUIRE(report.doi_identifiers.size() == 1U);
    CHECK(report.doi_identifiers.front() == "10.1000/AbC");
    REQUIRE(report.urls.size() == 1U);
    CHECK(report.urls.front() == "https://doi.org/10.1000/AbC");
}

TEST_CASE("Citation Auditor matches every author-year item in grouped citations") {
    const std::string document =
        "Prior studies agree (Smith, 2020; Jones, 2021). A follow-up confirmed this (Lee, 2019, 2022). "
        "Smith and Jones (2020) also agree.\n\n"
        "References\n"
        "Smith, J. (2020). A useful title. Journal of Tests.\n"
        "Jones, A. (2021). Another useful title. Test Review.\n"
        "Lee, S. (2019). First title. Test Review.\n"
        "Lee, S. (2022). Second title. Test Review.\n";

    const auto result = nudglet::diagnostics::audit_citations(document);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::CitationAuditReport>(result);
    CHECK(report.citation_count == 5U);
    CHECK(report.citation_style == nudglet::diagnostics::CitationStyle::author_year);
    CHECK(std::none_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::CitationFindingKind::missing_reference ||
               finding.kind == nudglet::diagnostics::CitationFindingKind::uncited_reference;
    }));
}

TEST_CASE("Citation Auditor reports bibliography entries as uncited when the body has no citations") {
    const std::string document = "A statement without any citation marker.\n\nReferences\n"
                                 "[1] Smith, J. (2020). A useful title. Journal of Tests.\n"
                                 "[2] Jones, A. (2021). Another useful title. Test Review.\n"
                                 "\nAn unstructured source with no recognizable author or year.\n";

    const auto result = nudglet::diagnostics::audit_citations(document);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::CitationAuditReport>(result);
    CHECK(report.citation_count == 0U);
    CHECK(std::count_if(report.findings.begin(), report.findings.end(), [](const auto& finding) {
              return finding.kind == nudglet::diagnostics::CitationFindingKind::uncited_reference;
          }) == 3);
}

TEST_CASE("Citation Auditor respects the detected style when checking uncited entries") {
    const std::string author_year_document = "This was reported earlier (Smith, 2020).\n\nReferences\n"
                                             "[1] Smith, J. (2020). A useful title. Journal of Tests.\n";
    const auto author_year_result = nudglet::diagnostics::audit_citations(author_year_document);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(author_year_result));
    const auto& author_year_report = std::get<nudglet::diagnostics::CitationAuditReport>(author_year_result);
    CHECK(std::none_of(
        author_year_report.findings.begin(), author_year_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::CitationFindingKind::uncited_reference;
        }));
    CHECK(std::any_of(
        author_year_report.findings.begin(), author_year_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::CitationFindingKind::inconsistent_formatting;
        }));

    const std::string numeric_document = "This was reported earlier [1].\n\nReferences\n"
                                         "Smith, J. (2020). A useful title. Journal of Tests.\n";
    const auto numeric_result = nudglet::diagnostics::audit_citations(numeric_document);
    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(numeric_result));
    const auto& numeric_report = std::get<nudglet::diagnostics::CitationAuditReport>(numeric_result);
    CHECK(
        std::none_of(numeric_report.findings.begin(), numeric_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::CitationFindingKind::uncited_reference;
        }));
    CHECK(
        std::any_of(numeric_report.findings.begin(), numeric_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::CitationFindingKind::missing_reference;
        }));
    CHECK(
        std::any_of(numeric_report.findings.begin(), numeric_report.findings.end(), [](const auto& finding) {
            return finding.kind == nudglet::diagnostics::CitationFindingKind::inconsistent_formatting;
        }));
}

TEST_CASE("Citation Auditor reports missing, uncited, duplicate, malformed, and mixed-style items") {
    const std::string document = "Numeric citation [1, 4], an author-year citation (Smith, 2020), and a bad "
                                 "DOI label: DOI: not-a-doi.\n\n"
                                 "Bibliography\n"
                                 "[1] Smith, J. (2020). A title. Journal. DOI: 10.bad/invalid.\n"
                                 "[1] Smith, J. (2020). A title. Journal. DOI: 10.bad/invalid.\n"
                                 "[2] Uncited, A. (2021). Another title. Journal.\n";

    const auto result = nudglet::diagnostics::audit_citations(document);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::CitationAuditReport>(result);
    CHECK(report.citation_style == nudglet::diagnostics::CitationStyle::mixed);
    CHECK(report.reference_count == 3U);
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::CitationFindingKind::missing_reference &&
               finding.found_text == "[1, 4]";
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::CitationFindingKind::duplicate_reference;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::CitationFindingKind::invalid_doi;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::CitationFindingKind::uncited_reference;
    }));
    CHECK(std::any_of(report.findings.begin(), report.findings.end(), [](const auto& finding) {
        return finding.kind == nudglet::diagnostics::CitationFindingKind::inconsistent_formatting;
    }));
}

TEST_CASE("Citation Auditor rejects invalid UTF-8, excessive inputs, and cancelled operations") {
    const std::string invalid_utf8("\xFF", 1U);
    const auto invalid = nudglet::diagnostics::audit_citations(invalid_utf8);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(invalid));
    CHECK(std::get<nudglet::OperationError>(invalid).code == nudglet::OperationErrorCode::invalid_input);

    const std::string oversized(nudglet::diagnostics::kCitationAuditMaximumInputBytes + 1U, 'a');
    const auto excessive = nudglet::diagnostics::audit_citations(oversized);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(excessive));
    CHECK(std::get<nudglet::OperationError>(excessive).code == nudglet::OperationErrorCode::invalid_input);

    const std::string excessive_lines(nudglet::diagnostics::kCitationAuditMaximumLines, '\n');
    const auto too_many_lines = nudglet::diagnostics::audit_citations(excessive_lines);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_many_lines));
    CHECK(std::get<nudglet::OperationError>(too_many_lines).code ==
          nudglet::OperationErrorCode::invalid_input);

    std::string excessive_references = "References\n";
    for (std::size_t index = 0; index <= nudglet::diagnostics::kCitationAuditMaximumReferences; ++index) {
        excessive_references += "1. Entry\n";
    }
    const auto too_many_references = nudglet::diagnostics::audit_citations(excessive_references);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(too_many_references));
    CHECK(std::get<nudglet::OperationError>(too_many_references).code ==
          nudglet::OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    const auto cancelled = nudglet::diagnostics::audit_citations("Text [1].", cancellation.get_token());
    REQUIRE(std::holds_alternative<nudglet::OperationError>(cancelled));
    CHECK(std::get<nudglet::OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

TEST_CASE("Citation Auditor handles long runs of unmatched delimiters in bounded time") {
    const std::string adversarial(500'000U, '(');

    const auto result = nudglet::diagnostics::audit_citations(adversarial);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(result));
    CHECK(std::get<nudglet::diagnostics::CitationAuditReport>(result).citation_count == 0U);
}

TEST_CASE("Citation Auditor preserves balanced parentheses in DOI suffixes and extracted URLs") {
    const std::string document = "See https://example.test/article_(review) and 10.1000/name_(supplement).\n";

    const auto result = nudglet::diagnostics::audit_citations(document);

    REQUIRE(std::holds_alternative<nudglet::diagnostics::CitationAuditReport>(result));
    const auto& report = std::get<nudglet::diagnostics::CitationAuditReport>(result);
    REQUIRE(report.urls.size() == 1U);
    CHECK(report.urls.front() == "https://example.test/article_(review)");
    REQUIRE(report.doi_identifiers.size() == 1U);
    CHECK(report.doi_identifiers.front() == "10.1000/name_(supplement)");
}

TEST_CASE("Citation Auditor requires network consent and blocks private URL destinations") {
    const std::vector<std::string> urls{"http://127.0.0.1/private", "https://[::1]/private",
                                        "https://[3fff::1]/documentation"};
    const nudglet::diagnostics::CitationNetworkOptions no_consent{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = false};
    const auto denied = nudglet::diagnostics::check_citation_network_targets({}, urls, no_consent);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(denied));
    CHECK(std::get<nudglet::OperationError>(denied).code == nudglet::OperationErrorCode::permission_denied);

    const nudglet::diagnostics::CitationNetworkOptions consented{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = true};
    const auto blocked = nudglet::diagnostics::check_citation_network_targets({}, urls, consented);
    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(blocked));
    const auto& checks = std::get<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(blocked);
    REQUIRE(checks.size() == 3U);
    CHECK(checks[0].status == nudglet::diagnostics::CitationNetworkStatus::blocked_address);
    CHECK(checks[1].status == nudglet::diagnostics::CitationNetworkStatus::blocked_address);
    CHECK(checks[2].status == nudglet::diagnostics::CitationNetworkStatus::blocked_address);
}

TEST_CASE("Citation Auditor rejects credential-bearing and nonstandard-port URLs before connecting") {
    const std::vector<std::string> urls{"https://user:secret@example.com/private?token=secret",
                                        "http://example.com:8080/private",
                                        "https://b\u00FCcher.example:8443/private"};
    const nudglet::diagnostics::CitationNetworkOptions options{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = true};
    const auto result = nudglet::diagnostics::check_citation_network_targets({}, urls, options);

    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(result));
    const auto& checks = std::get<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(result);
    REQUIRE(checks.size() == 3U);
    CHECK(checks[0].status == nudglet::diagnostics::CitationNetworkStatus::invalid_target);
    CHECK(checks[1].status == nudglet::diagnostics::CitationNetworkStatus::invalid_target);
    CHECK(checks[2].status == nudglet::diagnostics::CitationNetworkStatus::invalid_target);
    CHECK(checks[0].target.find("secret") == std::string::npos);
    CHECK(checks[0].target.find("user") == std::string::npos);
    CHECK(checks[0].target.find("https://example.com/private") == 0U);
    CHECK(checks[2].explanation.find("standard HTTP") != std::string::npos);
}

TEST_CASE("Citation Auditor bounds remote target counts and rejects malformed DOIs without connecting") {
    std::vector<std::string> too_many_urls(nudglet::diagnostics::kCitationNetworkMaximumTargets + 1U,
                                           "http://127.0.0.1/");
    const nudglet::diagnostics::CitationNetworkOptions url_options{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = true};
    const auto excessive =
        nudglet::diagnostics::check_citation_network_targets({}, too_many_urls, url_options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(excessive));
    CHECK(std::get<nudglet::OperationError>(excessive).code == nudglet::OperationErrorCode::invalid_input);

    const std::vector<std::string> invalid_dois{"10.bad/not-a-doi"};
    const nudglet::diagnostics::CitationNetworkOptions doi_options{
        .resolve_dois = true, .check_urls = false, .user_confirmed_network_access = true};
    const auto invalid = nudglet::diagnostics::check_citation_network_targets(invalid_dois, {}, doi_options);
    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(invalid));
    const auto& checks = std::get<std::vector<nudglet::diagnostics::CitationNetworkCheck>>(invalid);
    REQUIRE(checks.size() == 1U);
    CHECK(checks.front().status == nudglet::diagnostics::CitationNetworkStatus::invalid_target);
}

TEST_CASE("Citation Auditor bounds remote target bytes before parsing or encoding") {
    const std::vector<std::string> too_large_urls{
        "https://example.com/" + std::string(nudglet::diagnostics::kCitationNetworkMaximumTargetBytes, 'a')};
    const nudglet::diagnostics::CitationNetworkOptions url_options{
        .resolve_dois = false, .check_urls = true, .user_confirmed_network_access = true};
    const auto oversized_url =
        nudglet::diagnostics::check_citation_network_targets({}, too_large_urls, url_options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(oversized_url));
    CHECK(std::get<nudglet::OperationError>(oversized_url).code ==
          nudglet::OperationErrorCode::invalid_input);

    std::vector<std::string> excessive_total_urls;
    for (std::size_t index = 0; index < 9U; ++index) {
        excessive_total_urls.push_back("https://example.com/" +
                                       std::string(nudglet::diagnostics::kCitationNetworkMaximumTargetBytes -
                                                       std::string_view("https://example.com/").size(),
                                                   'a'));
    }
    const auto excessive_total =
        nudglet::diagnostics::check_citation_network_targets({}, excessive_total_urls, url_options);
    REQUIRE(std::holds_alternative<nudglet::OperationError>(excessive_total));
    CHECK(std::get<nudglet::OperationError>(excessive_total).code ==
          nudglet::OperationErrorCode::invalid_input);
}
