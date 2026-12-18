// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/workers/media_worker_protocol.h"

#include <catch2/catch_test_macros.hpp>
#include <nlohmann/json.hpp>

#include <cstdint>
#include <string>
#include <variant>

namespace {

using Json = nlohmann::json;

std::string valid_request() {
    return Json{{"protocol_version", nudglet::workers::kMediaWorkerProtocolVersion},
                {"operation", "probe"},
                {"media_path", "/media/sample.mp4"},
                {"maximum_probe_bytes", 4U << 20U}}
        .dump();
}

std::string valid_probe() {
    return Json{{"protocol_version", nudglet::workers::kMediaWorkerProtocolVersion},
                {"format_name", "mov,mp4,m4a,3gp,3g2,mj2"},
                {"format_long_name", "QuickTime / MOV"},
                {"duration_microseconds", 1'500'000U},
                {"stream_count", 2U},
                {"streams", Json::array({Json{{"index", 0U},
                                              {"type", "video"},
                                              {"codec_name", "h264"},
                                              {"width", 1920U},
                                              {"height", 1080U},
                                              {"sample_rate_hz", 0U},
                                              {"channels", 0U}},
                                          Json{{"index", 1U},
                                               {"type", "audio"},
                                               {"codec_name", "aac"},
                                               {"width", 0U},
                                               {"height", 0U},
                                               {"sample_rate_hz", 48'000U},
                                               {"channels", 2U}}})}}
        .dump();
}

} // namespace

TEST_CASE("Media worker request validates shape, version, operation, path, and probe budget") {
    const auto accepted = nudglet::workers::decode_media_worker_probe_request(valid_request());
    REQUIRE(std::holds_alternative<nudglet::workers::MediaWorkerProbeRequest>(accepted));
    const auto& request = std::get<nudglet::workers::MediaWorkerProbeRequest>(accepted);
    CHECK(request.media_path == "/media/sample.mp4");
    CHECK(request.maximum_probe_bytes == (4U << 20U));

    const auto rejects = [](const Json& value) {
        return std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_media_worker_probe_request(value.dump()));
    };
    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_request());
        value["protocol_version"] = 2U;
        CHECK(rejects(value));
    }
    SECTION("unsupported operation") {
        auto value = Json::parse(valid_request());
        value["operation"] = "list_entries";
        CHECK(rejects(value));
    }
    SECTION("extra member") {
        auto value = Json::parse(valid_request());
        value["archive_path"] = "C:/input.zip";
        CHECK(rejects(value));
    }
    SECTION("missing path") {
        auto value = Json::parse(valid_request());
        value.erase("media_path");
        CHECK(rejects(value));
    }
    SECTION("empty path") {
        auto value = Json::parse(valid_request());
        value["media_path"] = "";
        CHECK(rejects(value));
    }
    SECTION("over-long path") {
        auto value = Json::parse(valid_request());
        value["media_path"] =
            std::string(nudglet::workers::kMediaWorkerMaximumMediaPathBytes + 1U, 'a');
        CHECK(rejects(value));
    }
    SECTION("NUL byte in path") {
        auto value = Json::parse(valid_request());
        value["media_path"] = std::string("/media/sample\0.mp4", 18U);
        CHECK(rejects(value));
    }
    SECTION("remote URL is never a local media path") {
        auto value = Json::parse(valid_request());
        value["media_path"] = "https://example.org/sample.mp4";
        CHECK(rejects(value));
    }
    SECTION("pseudo protocol is rejected") {
        auto value = Json::parse(valid_request());
        value["media_path"] = "concat:/tmp/list.txt";
        CHECK(rejects(value));
    }
    SECTION("zero probe budget") {
        auto value = Json::parse(valid_request());
        value["maximum_probe_bytes"] = 0U;
        CHECK(rejects(value));
    }
    SECTION("probe budget above the hard cap") {
        auto value = Json::parse(valid_request());
        value["maximum_probe_bytes"] = nudglet::workers::kMediaWorkerMaximumProbeBytes + 1U;
        CHECK(rejects(value));
    }
}

TEST_CASE("Media worker request rejects duplicate members and malformed envelopes") {
    const auto duplicate = std::string{
        R"({"protocol_version":1,"operation":"probe","media_path":"/a.mp4",)"} +
        R"("media_path":"/b.mp4","maximum_probe_bytes":1024})";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe_request(duplicate)));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe_request("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe_request("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe_request(
            std::string(nudglet::workers::kMediaWorkerMaximumRequestBytes + 1U, ' '))));
}

TEST_CASE("Media worker probe validates version, stream entries, and bounded fields") {
    const auto decoded = nudglet::workers::decode_media_worker_probe(valid_probe());
    REQUIRE(std::holds_alternative<nudglet::workers::MediaWorkerProbe>(decoded));
    const auto& probe = std::get<nudglet::workers::MediaWorkerProbe>(decoded);
    CHECK(probe.format_name == "mov,mp4,m4a,3gp,3g2,mj2");
    CHECK(probe.format_long_name == "QuickTime / MOV");
    REQUIRE(probe.duration_microseconds.has_value());
    CHECK(*probe.duration_microseconds == 1'500'000U);
    REQUIRE(probe.streams.size() == 2U);
    CHECK(probe.streams[0].type == nudglet::workers::MediaWorkerStreamType::video);
    CHECK(probe.streams[0].width == 1920U);
    CHECK(probe.streams[0].height == 1080U);
    CHECK(probe.streams[1].type == nudglet::workers::MediaWorkerStreamType::audio);
    CHECK(probe.streams[1].sample_rate_hz == 48'000U);
    CHECK(probe.streams[1].channels == 2U);
}

TEST_CASE("Media worker probe accepts an unknown duration and an empty stream list") {
    const auto payload = Json{{"protocol_version", nudglet::workers::kMediaWorkerProtocolVersion},
                              {"format_name", "wav"},
                              {"format_long_name", ""},
                              {"duration_microseconds", nullptr},
                              {"stream_count", 0U},
                              {"streams", Json::array()}}
                             .dump();
    const auto decoded = nudglet::workers::decode_media_worker_probe(payload);
    REQUIRE(std::holds_alternative<nudglet::workers::MediaWorkerProbe>(decoded));
    CHECK_FALSE(std::get<nudglet::workers::MediaWorkerProbe>(decoded).duration_microseconds.has_value());
    CHECK(std::get<nudglet::workers::MediaWorkerProbe>(decoded).streams.empty());
}

TEST_CASE("Media worker probe rejects inconsistent counts, unknown types, and out-of-range fields") {
    const auto rejects = [](const Json& value) {
        return std::holds_alternative<nudglet::OperationError>(
            nudglet::workers::decode_media_worker_probe(value.dump()));
    };
    SECTION("stream count does not match the array") {
        auto value = Json::parse(valid_probe());
        value["stream_count"] = 3U;
        CHECK(rejects(value));
    }
    SECTION("unknown stream type") {
        auto value = Json::parse(valid_probe());
        value["streams"][0]["type"] = "hologram";
        CHECK(rejects(value));
    }
    SECTION("non-sequential stream index") {
        auto value = Json::parse(valid_probe());
        value["streams"][1]["index"] = 5U;
        CHECK(rejects(value));
    }
    SECTION("empty codec name") {
        auto value = Json::parse(valid_probe());
        value["streams"][0]["codec_name"] = "";
        CHECK(rejects(value));
    }
    SECTION("over-long codec name") {
        auto value = Json::parse(valid_probe());
        value["streams"][0]["codec_name"] =
            std::string(nudglet::workers::kMediaWorkerMaximumStringBytes + 1U, 'a');
        CHECK(rejects(value));
    }
    SECTION("control byte in format name") {
        auto value = Json::parse(valid_probe());
        value["format_name"] = std::string("mov") + '\x01' + "mp4";
        CHECK(rejects(value));
    }
    SECTION("dimension above the cap") {
        auto value = Json::parse(valid_probe());
        value["streams"][0]["width"] = nudglet::workers::kMediaWorkerMaximumDimension + 1U;
        CHECK(rejects(value));
    }
    SECTION("sample rate above the cap") {
        auto value = Json::parse(valid_probe());
        value["streams"][1]["sample_rate_hz"] = nudglet::workers::kMediaWorkerMaximumSampleRateHz + 1U;
        CHECK(rejects(value));
    }
    SECTION("channel count above the cap") {
        auto value = Json::parse(valid_probe());
        value["streams"][1]["channels"] = nudglet::workers::kMediaWorkerMaximumChannels + 1U;
        CHECK(rejects(value));
    }
    SECTION("negative duration") {
        auto value = Json::parse(valid_probe());
        value["duration_microseconds"] = -1;
        CHECK(rejects(value));
    }
    SECTION("duration of an unsupported type") {
        auto value = Json::parse(valid_probe());
        value["duration_microseconds"] = "long";
        CHECK(rejects(value));
    }
    SECTION("malformed stream entry") {
        auto value = Json::parse(valid_probe());
        value["streams"][1].erase("channels");
        CHECK(rejects(value));
    }
    SECTION("wrong protocol version") {
        auto value = Json::parse(valid_probe());
        value["protocol_version"] = 2U;
        CHECK(rejects(value));
    }
}

TEST_CASE("Media worker probe rejects duplicate members and malformed envelopes") {
    const auto duplicate = std::string{
        R"({"protocol_version":1,"format_name":"mp4","format_long_name":"","duration_microseconds":null,)"} +
        R"("stream_count":0,"stream_count":1,"streams":[]})";
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe(duplicate)));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe("[]")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe("")));
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::decode_media_worker_probe(
            std::string(nudglet::workers::kMediaWorkerMaximumReportBytes + 1U, ' '))));
}

TEST_CASE("Media worker stream type names round-trip") {
    using nudglet::workers::MediaWorkerStreamType;
    for (const auto type : {MediaWorkerStreamType::video, MediaWorkerStreamType::audio,
                            MediaWorkerStreamType::subtitle, MediaWorkerStreamType::data,
                            MediaWorkerStreamType::attachment, MediaWorkerStreamType::other}) {
        const auto decoded = nudglet::workers::media_stream_type_from_string(
            nudglet::workers::to_string(type));
        REQUIRE(std::holds_alternative<MediaWorkerStreamType>(decoded));
        CHECK(std::get<MediaWorkerStreamType>(decoded) == type);
    }
    CHECK(std::holds_alternative<nudglet::OperationError>(
        nudglet::workers::media_stream_type_from_string("hologram")));
}
