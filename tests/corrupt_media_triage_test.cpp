// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/corrupt_media_triage.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::CorruptMediaFindingCode;
using nudglet::diagnostics::CorruptMediaTriageOptions;
using nudglet::diagnostics::CorruptMediaTriageReport;
using nudglet::diagnostics::triage_corrupt_media;

void append_be32(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>((value >> 24U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

std::string atom(std::string_view type, std::string_view payload) {
    REQUIRE(type.size() == 4U);
    std::string result;
    append_be32(result, static_cast<std::uint32_t>(payload.size() + 8U));
    result.append(type);
    result.append(payload);
    return result;
}

std::string full_box_prefix() { return std::string(4U, '\0'); }

std::string make_v0_header(std::uint32_t time_scale, std::uint32_t duration, std::size_t minimum_size) {
    std::string result = full_box_prefix();
    append_be32(result, 0U); // creation time
    append_be32(result, 0U); // modification time
    append_be32(result, time_scale);
    append_be32(result, duration);
    if (result.size() < minimum_size) result.append(minimum_size - result.size(), '\0');
    return result;
}

std::string make_one_sample_movie(std::uint32_t sample_offset) {
    std::string ftyp_payload = "isom";
    append_be32(ftyp_payload, 0U);
    ftyp_payload += "isom";
    const auto ftyp = atom("ftyp", ftyp_payload);

    std::string sample_description = full_box_prefix();
    append_be32(sample_description, 1U);
    sample_description += atom("mp4v", {});

    std::string time_to_sample = full_box_prefix();
    append_be32(time_to_sample, 1U);
    append_be32(time_to_sample, 1U);
    append_be32(time_to_sample, 1'000U);

    std::string sample_to_chunk = full_box_prefix();
    append_be32(sample_to_chunk, 1U);
    append_be32(sample_to_chunk, 1U);
    append_be32(sample_to_chunk, 1U);
    append_be32(sample_to_chunk, 1U);

    std::string sample_size = full_box_prefix();
    append_be32(sample_size, 0U); // Per-sample sizes follow.
    append_be32(sample_size, 1U);
    append_be32(sample_size, 4U);

    std::string chunk_offset = full_box_prefix();
    append_be32(chunk_offset, 1U);
    append_be32(chunk_offset, sample_offset);

    const auto stbl = atom("stbl", atom("stsd", sample_description) + atom("stts", time_to_sample) +
                                         atom("stsc", sample_to_chunk) + atom("stsz", sample_size) +
                                         atom("stco", chunk_offset));
    const auto minf = atom("minf", stbl);
    std::string handler = full_box_prefix();
    append_be32(handler, 0U);
    handler += "vide";
    handler.append(12U, '\0');
    const auto mdia = atom("mdia", atom("mdhd", make_v0_header(1'000U, 1'000U, 24U)) +
                                     atom("hdlr", handler) + minf);
    const auto trak = atom("trak", mdia);
    const auto moov = atom("moov", atom("mvhd", make_v0_header(1'000U, 1'000U, 100U)) + trak);

    return ftyp + atom("mdat", "DATA") + moov;
}

std::string make_fragmented_sample_movie(std::uint32_t run_offset) {
    const auto ftyp = atom("ftyp", std::string_view{"isom\0\0\0\0isom", 12U});

    std::string track_header = full_box_prefix();
    append_be32(track_header, 0U);
    append_be32(track_header, 0U);
    append_be32(track_header, 7U);
    append_be32(track_header, 0U);
    append_be32(track_header, 1'000U);
    track_header.append(84U - track_header.size(), '\0');

    std::string sample_description = full_box_prefix();
    append_be32(sample_description, 1U);
    sample_description += atom("mp4v", {});
    std::string empty_time = full_box_prefix();
    append_be32(empty_time, 0U);
    std::string empty_mapping = full_box_prefix();
    append_be32(empty_mapping, 0U);
    std::string empty_sizes = full_box_prefix();
    append_be32(empty_sizes, 0U);
    append_be32(empty_sizes, 0U);
    std::string empty_offsets = full_box_prefix();
    append_be32(empty_offsets, 0U);
    const auto stbl = atom("stbl", atom("stsd", sample_description) + atom("stts", empty_time) +
        atom("stsc", empty_mapping) + atom("stsz", empty_sizes) + atom("stco", empty_offsets));
    std::string handler = full_box_prefix();
    append_be32(handler, 0U);
    handler += "vide";
    handler.append(12U, '\0');
    const auto mdia = atom("mdia", atom("mdhd", make_v0_header(1'000U, 1'000U, 24U)) +
        atom("hdlr", handler) + atom("minf", stbl));
    std::string trex = full_box_prefix();
    append_be32(trex, 7U);
    append_be32(trex, 1U);
    append_be32(trex, 1'000U);
    append_be32(trex, 4U);
    append_be32(trex, 0U);
    const auto moov = atom("moov", atom("mvhd", make_v0_header(1'000U, 1'000U, 100U)) +
        atom("trak", atom("tkhd", track_header) + mdia) + atom("mvex", atom("trex", trex)));

    std::string movie_header = full_box_prefix();
    append_be32(movie_header, 1U);
    std::string track_header_fragment = full_box_prefix();
    track_header_fragment[1] = '\x02'; // default-base-is-moof
    append_be32(track_header_fragment, 7U);
    std::string decode_time = full_box_prefix();
    append_be32(decode_time, 0U);
    auto make_movie_fragment = [&](std::uint32_t offset) {
        std::string run = full_box_prefix();
        run[2] = '\x03'; // sample duration, sample size
        run[3] = '\x01'; // data offset
        append_be32(run, 1U);
        append_be32(run, offset);
        append_be32(run, 1'000U);
        append_be32(run, 4U);
        return atom("moof", atom("mfhd", movie_header) +
            atom("traf", atom("tfhd", track_header_fragment) + atom("tfdt", decode_time) + atom("trun", run)));
    };
    const auto provisional = make_movie_fragment(run_offset);
    const auto moof = make_movie_fragment(run_offset == 0U
        ? static_cast<std::uint32_t>(provisional.size() + 8U) : run_offset);
    return ftyp + moov + moof + atom("mdat", "DATA");
}

CorruptMediaTriageReport report_of(const OperationResult<CorruptMediaTriageReport>& result) {
    REQUIRE(std::holds_alternative<CorruptMediaTriageReport>(result));
    return std::get<CorruptMediaTriageReport>(result);
}

OperationError error_of(const OperationResult<CorruptMediaTriageReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

bool has_finding(const CorruptMediaTriageReport& report, CorruptMediaFindingCode code) {
    for (const auto& finding : report.findings) {
        if (finding.code == code) return true;
    }
    return false;
}

void write_be32(std::string& bytes, std::size_t offset, std::uint32_t value) {
    bytes[offset] = static_cast<char>((value >> 24U) & 0xFFU);
    bytes[offset + 1U] = static_cast<char>((value >> 16U) & 0xFFU);
    bytes[offset + 2U] = static_cast<char>((value >> 8U) & 0xFFU);
    bytes[offset + 3U] = static_cast<char>(value & 0xFFU);
}

TEST_CASE("Corrupt media triage validates classic MP4 sample indexes and media byte ranges") {
    const std::string ftyp = atom("ftyp", std::string_view{"isom\0\0\0\0isom", 12U});
    const auto report = report_of(triage_corrupt_media(make_one_sample_movie(
        static_cast<std::uint32_t>(ftyp.size() + 8U))));

    REQUIRE(report.recognized);
    REQUIRE(report.tracks.size() == 1U);
    CHECK(report.tracks.front().sample_count == 1U);
    CHECK(report.tracks.front().chunk_count == 1U);
    CHECK(report.tracks.front().sample_index_complete);
    CHECK_FALSE(has_finding(report, CorruptMediaFindingCode::missing_movie_index));
    CHECK_FALSE(has_finding(report, CorruptMediaFindingCode::chunk_outside_media_data));
}

TEST_CASE("Corrupt media triage checks fragmented MP4 timing and media-data ranges") {
    const auto report = report_of(triage_corrupt_media(make_fragmented_sample_movie(0U)));

    REQUIRE(report.movie_fragments_examined == 1U);
    REQUIRE(report.tracks.size() == 1U);
    CHECK(report.tracks.front().track_id == 7U);
    CHECK(report.tracks.front().fragment_sample_count == 1U);
    CHECK(report.tracks.front().fragment_index_complete);
    CHECK_FALSE(has_finding(report, CorruptMediaFindingCode::fragment_run_outside_media_data));
    CHECK_FALSE(has_finding(report, CorruptMediaFindingCode::missing_fragment_decode_time));
}

TEST_CASE("Corrupt media triage reports fragmented sample runs outside media data") {
    const auto report = report_of(triage_corrupt_media(make_fragmented_sample_movie(0x7FFF'FFFFU)));
    CHECK(has_finding(report, CorruptMediaFindingCode::fragment_run_outside_media_data));
    REQUIRE(report.tracks.size() == 1U);
    CHECK_FALSE(report.tracks.front().fragment_index_complete);
}

TEST_CASE("Corrupt media triage reports a chunk offset outside mdat without exposing payload") {
    const std::string ftyp = atom("ftyp", std::string_view{"isom\0\0\0\0isom", 12U});
    auto bytes = make_one_sample_movie(static_cast<std::uint32_t>(ftyp.size() + 8U));
    const auto table_type = bytes.find("stco");
    REQUIRE(table_type != std::string::npos);
    write_be32(bytes, table_type + 12U, 0x7FFF'FFFFU);

    const auto report = report_of(triage_corrupt_media(bytes));
    CHECK(has_finding(report, CorruptMediaFindingCode::chunk_outside_media_data));
    for (const auto& finding : report.findings) CHECK(finding.explanation.find("DATA") == std::string::npos);
}

TEST_CASE("Corrupt media triage reports truncated box framing and missing index atoms") {
    auto bytes = make_one_sample_movie(28U);
    const auto mdat_offset = bytes.find("mdat") - 4U;
    write_be32(bytes, mdat_offset, 0x1000U);
    const auto report = report_of(triage_corrupt_media(bytes));
    CHECK_FALSE(report.coverage_complete);
    CHECK(has_finding(report, CorruptMediaFindingCode::truncated_box));
    CHECK(has_finding(report, CorruptMediaFindingCode::missing_media_data));
}

TEST_CASE("Corrupt media triage honors caller limits and cancellation") {
    const std::string ftyp = atom("ftyp", std::string_view{"isom\0\0\0\0isom", 12U});
    const auto bytes = make_one_sample_movie(static_cast<std::uint32_t>(ftyp.size() + 8U));
    CorruptMediaTriageOptions options;
    options.maximum_tracks = 0U;
    const auto limited = report_of(triage_corrupt_media(bytes, options));
    CHECK_FALSE(limited.coverage_complete);
    CHECK(has_finding(limited, CorruptMediaFindingCode::track_limit_reached));

    std::stop_source source;
    source.request_stop();
    const auto cancelled = triage_corrupt_media(bytes, {}, source.get_token());
    REQUIRE(std::holds_alternative<OperationError>(cancelled));
    CHECK(error_of(cancelled).code == OperationErrorCode::cancelled);
}

} // namespace
