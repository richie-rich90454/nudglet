// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/ics_calendar_repair.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::diagnostics::IcsCalendarRepairOptions;
using nudglet::diagnostics::IcsFindingKind;
using nudglet::diagnostics::IcsCalendarRepairReport;
using nudglet::diagnostics::repair_ics_calendar;

[[nodiscard]] bool has_finding(const IcsCalendarRepairReport& report, IcsFindingKind kind) {
    for (const auto& finding : report.findings) {
        if (finding.kind == kind) return true;
    }
    return false;
}

[[nodiscard]] std::string make_utf16be(std::string_view ascii) {
    std::string bytes;
    bytes.push_back(static_cast<char>(0xfe));
    bytes.push_back(static_cast<char>(0xff));
    for (const unsigned char byte : ascii) {
        bytes.push_back('\0');
        bytes.push_back(static_cast<char>(byte));
    }
    return bytes;
}

TEST_CASE("ICS repair preserves recurrence semantics and normalizes only line framing") {
    const std::string input =
        "BEGIN:VCALENDAR\nVERSION:2.0\nPRODID:-//Nudglet//EN\n"
        "BEGIN:VEVENT\nUID:annual@example.test\nDTSTAMP:20260101T000000Z\n"
        "DTSTART;TZID=America/New_York:20260308T090000\n"
        "RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\nSUMMARY:Annual meeting\nEND:VEVENT\nEND:VCALENDAR\n";

    const auto result = repair_ics_calendar(input);
    REQUIRE(std::holds_alternative<IcsCalendarRepairReport>(result));
    const auto& report = std::get<IcsCalendarRepairReport>(result);
    REQUIRE(report.events.size() == 1U);
    CHECK(report.events.front().recurrence_rule == "FREQ=YEARLY;BYMONTH=3;BYDAY=2SU");
    CHECK(report.normalized_preview.find("RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\r\n") != std::string::npos);
    CHECK(report.normalized_preview.find("DTSTART;TZID=America/New_York:20260308T090000\r\n") != std::string::npos);
    CHECK(has_finding(report, IcsFindingKind::noncanonical_line_ending));
    CHECK(has_finding(report, IcsFindingKind::missing_timezone_definition));
}

TEST_CASE("ICS repair groups exact duplicate events while retaining both source events") {
    const std::string input =
        "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n"
        "BEGIN:VEVENT\r\nUID:first@example.test\r\nDTSTAMP:20260101T000000Z\r\n"
        "DTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\nSUMMARY:Holiday\r\nEND:VEVENT\r\n"
        "BEGIN:VEVENT\r\nUID:second@example.test\r\nDTSTAMP:20260201T000000Z\r\n"
        "DTSTART:20261224T180000Z\r\nDTEND:20261224T190000Z\r\nSUMMARY:Holiday\r\nEND:VEVENT\r\n"
        "END:VCALENDAR\r\n";

    const auto result = repair_ics_calendar(input);
    REQUIRE(std::holds_alternative<IcsCalendarRepairReport>(result));
    const auto& report = std::get<IcsCalendarRepairReport>(result);
    REQUIRE(report.events.size() == 2U);
    REQUIRE(report.duplicate_groups.size() == 1U);
    CHECK(report.duplicate_groups.front().event_indexes == std::vector<std::size_t>{1U, 2U});
    CHECK(has_finding(report, IcsFindingKind::duplicate_event));
    CHECK(report.normalized_preview.find("UID:first@example.test") != std::string::npos);
    CHECK(report.normalized_preview.find("UID:second@example.test") != std::string::npos);
}

TEST_CASE("ICS repair accepts complete embedded timezone observances") {
    const std::string input =
        "BEGIN:VCALENDAR\r\nVERSION:2.0\r\n"
        "BEGIN:VTIMEZONE\r\nTZID:America/New_York\r\n"
        "BEGIN:STANDARD\r\nDTSTART:20261101T020000\r\nTZOFFSETFROM:-0400\r\nTZOFFSETTO:-0500\r\n"
        "RRULE:FREQ=YEARLY;BYMONTH=11;BYDAY=1SU\r\nEND:STANDARD\r\n"
        "BEGIN:DAYLIGHT\r\nDTSTART:20260308T020000\r\nTZOFFSETFROM:-0500\r\nTZOFFSETTO:-0400\r\n"
        "RRULE:FREQ=YEARLY;BYMONTH=3;BYDAY=2SU\r\nEND:DAYLIGHT\r\nEND:VTIMEZONE\r\n"
        "BEGIN:VEVENT\r\nUID:timezone-event@example.test\r\nDTSTAMP:20260101T000000Z\r\n"
        "DTSTART;TZID=America/New_York:20260308T090000\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";

    const auto result = repair_ics_calendar(input);
    REQUIRE(std::holds_alternative<IcsCalendarRepairReport>(result));
    const auto& report = std::get<IcsCalendarRepairReport>(result);
    CHECK_FALSE(has_finding(report, IcsFindingKind::broken_timezone_definition));
    CHECK_FALSE(has_finding(report, IcsFindingKind::missing_timezone_definition));
}

TEST_CASE("ICS repair diagnoses invalid dates, unsafe recurrence rules, and absent UIDs") {
    const std::string input =
        "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\n"
        "DTSTART:20260230T090000Z\r\nDTEND:20260230T080000Z\r\n"
        "RRULE:FREQ=DAILY;COUNT=2;UNTIL=20270101T000000Z\r\n"
        "END:VEVENT\r\nEND:VCALENDAR\r\n";

    const auto result = repair_ics_calendar(input);
    REQUIRE(std::holds_alternative<IcsCalendarRepairReport>(result));
    const auto& report = std::get<IcsCalendarRepairReport>(result);
    CHECK(has_finding(report, IcsFindingKind::invalid_timestamp));
    CHECK(has_finding(report, IcsFindingKind::invalid_recurrence_rule));
    CHECK(has_finding(report, IcsFindingKind::missing_event_identifier));
    CHECK(report.duplicate_groups.empty());
}

TEST_CASE("ICS repair decodes UTF-16 BOM input and wraps preview lines within 75 UTF-8 octets") {
    const std::string content = "BEGIN:VCALENDAR\r\nVERSION:2.0\r\nBEGIN:VEVENT\r\nUID:x\r\n"
                                "DTSTART:20261224T180000Z\r\nSUMMARY:" + std::string(90U, 'a') +
                                "\r\nEND:VEVENT\r\nEND:VCALENDAR\r\n";
    const auto input = make_utf16be(content);
    const auto result = repair_ics_calendar(input);
    REQUIRE(std::holds_alternative<IcsCalendarRepairReport>(result));
    const auto& report = std::get<IcsCalendarRepairReport>(result);
    CHECK(report.detected_encoding == "UTF-16BE BOM");
    CHECK(report.input_was_converted);
    REQUIRE(report.preview_available);
    std::size_t start = 0U;
    while (start < report.normalized_preview.size()) {
        const auto end = report.normalized_preview.find("\r\n", start);
        REQUIRE(end != std::string::npos);
        CHECK(end - start <= 75U);
        start = end + 2U;
    }
}

TEST_CASE("ICS repair rejects malformed UTF-8 without returning a preview") {
    std::string input = "BEGIN:VCALENDAR\r\nX-TEST:";
    input.push_back(static_cast<char>(0xff));
    input += "\r\nEND:VCALENDAR\r\n";
    const auto result = repair_ics_calendar(input);
    REQUIRE(std::holds_alternative<IcsCalendarRepairReport>(result));
    const auto& report = std::get<IcsCalendarRepairReport>(result);
    CHECK_FALSE(report.preview_available);
    CHECK(report.normalized_preview.empty());
    CHECK(has_finding(report, IcsFindingKind::invalid_utf8));
}

TEST_CASE("ICS repair enforces configured limits and honors cancellation") {
    IcsCalendarRepairOptions options;
    options.maximum_input_bytes = 8U;
    const auto too_large = repair_ics_calendar("BEGIN:VCALENDAR", options);
    REQUIRE(std::holds_alternative<OperationError>(too_large));

    std::stop_source source;
    source.request_stop();
    const auto cancelled = repair_ics_calendar("BEGIN:VCALENDAR\r\nEND:VCALENDAR\r\n", {}, source.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(std::get<OperationError>(cancelled).code == nudglet::OperationErrorCode::cancelled);
}

} // namespace
