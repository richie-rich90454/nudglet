// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/media_compatibility_doctor.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <cmath>
#include <stop_token>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::MediaCompatibilityOptions;
using nudglet::diagnostics::MediaCompatibilityReport;
using nudglet::diagnostics::MediaCorrectionKind;
using nudglet::diagnostics::MediaContainerKind;
using nudglet::diagnostics::MediaFieldStatus;
using nudglet::diagnostics::MediaStreamKind;
using nudglet::diagnostics::inspect_media_compatibility;

void append_be16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

void append_be32(std::string& bytes, std::uint32_t value) {
    bytes.push_back(static_cast<char>((value >> 24U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 16U) & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
    bytes.push_back(static_cast<char>(value & 0xFFU));
}

void append_le16(std::string& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<char>(value & 0xFFU));
    bytes.push_back(static_cast<char>((value >> 8U) & 0xFFU));
}

void append_le32(std::string& bytes, std::uint32_t value) {
    for (unsigned int shift = 0U; shift < 32U; shift += 8U) {
        bytes.push_back(static_cast<char>((value >> shift) & 0xFFU));
    }
}

std::string mp4_box(std::string_view type, std::string_view payload) {
    REQUIRE(type.size() == 4U);
    std::string result;
    append_be32(result, static_cast<std::uint32_t>(payload.size() + 8U));
    result.append(type);
    result.append(payload);
    return result;
}

std::string make_video_track(std::string_view entry_code = "avc1",
                             std::string_view config_code = "avcC",
                             std::string_view config = std::string_view("\x01\x64\0\x1f\xff\xe0", 6U)) {
    std::string sample_entry(78U, '\0');
    sample_entry[7U] = '\x01';
    sample_entry[24U] = static_cast<char>(0x07U);
    sample_entry[25U] = static_cast<char>(0x80U); // 1920 pixels.
    sample_entry[26U] = static_cast<char>(0x04U);
    sample_entry[27U] = static_cast<char>(0x38U); // 1080 pixels.
    sample_entry += mp4_box(config_code, config);
    const auto description = mp4_box("stsd", std::string(4U, '\0') + std::string("\0\0\0\1", 4U) +
                                                mp4_box(entry_code, sample_entry));

    std::string timing(4U, '\0');
    append_be32(timing, 1U);
    append_be32(timing, 60U);
    append_be32(timing, 1'000U);
    const auto stts = mp4_box("stts", timing);
    const auto stbl = mp4_box("stbl", description + stts);
    const auto minf = mp4_box("minf", stbl);

    std::string mdhd(4U, '\0');
    append_be32(mdhd, 0U);
    append_be32(mdhd, 0U);
    append_be32(mdhd, 60'000U);
    append_be32(mdhd, 60'000U);
    append_be16(mdhd, 0x55C4U);
    append_be16(mdhd, 0U);
    const auto mdhd_box = mp4_box("mdhd", mdhd);

    std::string hdlr(4U, '\0');
    append_be32(hdlr, 0U);
    hdlr += "vide";
    hdlr.append(12U, '\0');
    const auto hdlr_box = mp4_box("hdlr", hdlr);
    return mp4_box("trak", mp4_box("mdia", mdhd_box + hdlr_box + minf));
}

std::string make_audio_track() {
    std::string decoder_config;
    decoder_config.push_back(static_cast<char>(0x40U));
    decoder_config.push_back(static_cast<char>(0x15U));
    decoder_config.append(3U + 4U + 4U, '\0');
    decoder_config.push_back(static_cast<char>(0x05U));
    decoder_config.push_back(static_cast<char>(0x02U));
    decoder_config.push_back(static_cast<char>(0x11U));
    decoder_config.push_back(static_cast<char>(0x90U)); // AAC-LC, 48 kHz, stereo.
    std::string es_descriptor;
    append_be16(es_descriptor, 1U);
    es_descriptor.push_back('\0');
    es_descriptor.push_back(static_cast<char>(0x04U));
    es_descriptor.push_back(static_cast<char>(decoder_config.size()));
    es_descriptor += decoder_config;
    std::string esds(4U, '\0');
    esds.push_back(static_cast<char>(0x03U));
    esds.push_back(static_cast<char>(es_descriptor.size()));
    esds += es_descriptor;

    std::string sample_entry(28U, '\0');
    sample_entry[7U] = '\x01';
    sample_entry[16U] = '\0';
    sample_entry[17U] = '\x02';
    sample_entry[18U] = '\0';
    sample_entry[19U] = '\x10';
    sample_entry[24U] = static_cast<char>(0xBBU);
    sample_entry[25U] = static_cast<char>(0x80U); // 48000 << 16 in 16.16 fixed point.
    sample_entry += mp4_box("esds", esds);
    const auto description = mp4_box("stsd", std::string(4U, '\0') + std::string("\0\0\0\1", 4U) +
                                                mp4_box("mp4a", sample_entry));
    std::string timing(4U, '\0');
    append_be32(timing, 1U);
    append_be32(timing, 1'000U);
    append_be32(timing, 1'024U);
    const auto stts = mp4_box("stts", timing);
    const auto stbl = mp4_box("stbl", description + stts);
    const auto minf = mp4_box("minf", stbl);
    std::string mdhd(4U, '\0');
    append_be32(mdhd, 0U);
    append_be32(mdhd, 0U);
    append_be32(mdhd, 48'000U);
    append_be32(mdhd, 48'000U);
    append_be16(mdhd, 0x55C4U);
    append_be16(mdhd, 0U);
    std::string hdlr(4U, '\0');
    append_be32(hdlr, 0U);
    hdlr += "soun";
    hdlr.append(12U, '\0');
    return mp4_box("trak", mp4_box("mdia", mp4_box("mdhd", mdhd) + mp4_box("hdlr", hdlr) + minf));
}

std::string make_mp4(bool with_audio = false) {
    std::string ftyp_payload = "isom";
    append_be32(ftyp_payload, 0U);
    ftyp_payload += "isom";
    std::string tracks = make_video_track();
    if (with_audio) tracks += make_audio_track();
    return mp4_box("ftyp", ftyp_payload) + mp4_box("moov", tracks);
}

std::string make_mp4_with_track(std::string_view track) {
    std::string ftyp_payload = "isom";
    append_be32(ftyp_payload, 0U);
    ftyp_payload += "isom";
    return mp4_box("ftyp", ftyp_payload) + mp4_box("moov", track);
}

std::string make_subtitle_track() {
    const auto description = mp4_box("stsd", std::string(4U, '\0') + std::string("\0\0\0\1", 4U) +
                                                mp4_box("wvtt", std::string_view{}));
    const auto stbl = mp4_box("stbl", description);
    const auto minf = mp4_box("minf", stbl);
    std::string hdlr(4U, '\0');
    append_be32(hdlr, 0U);
    hdlr += "subt";
    hdlr.append(12U, '\0');
    return mp4_box("trak", mp4_box("mdia", mp4_box("hdlr", hdlr) + minf));
}

std::string riff_chunk(std::string_view name, std::string_view content) {
    REQUIRE(name.size() == 4U);
    std::string result(name);
    append_le32(result, static_cast<std::uint32_t>(content.size()));
    result.append(content);
    if ((content.size() & 1U) != 0U) result.push_back('\0');
    return result;
}

std::string make_avi_h264() {
    std::string stream_header(56U, '\0');
    stream_header.replace(0U, 4U, "vids");
    stream_header.replace(4U, 4U, "H264");
    stream_header[20U] = '\x01';
    stream_header[24U] = '\x1e';
    std::string bitmap_info(40U, '\0');
    bitmap_info[0U] = '\x28';
    bitmap_info[4U] = '\x80';
    bitmap_info[5U] = '\x07';
    bitmap_info[8U] = '\x38';
    bitmap_info[9U] = '\x04';
    bitmap_info[12U] = '\x01';
    bitmap_info[14U] = '\x18';
    bitmap_info.replace(16U, 4U, "H264");
    const auto stream_list = riff_chunk("LIST", "strl" + riff_chunk("strh", stream_header) +
                                                    riff_chunk("strf", bitmap_info));
    const auto header_list = riff_chunk("LIST", "hdrl" + stream_list);
    std::string body = "AVI ";
    body += header_list;
    body += riff_chunk("LIST", "movi");
    std::string avi = "RIFF";
    append_le32(avi, static_cast<std::uint32_t>(body.size()));
    avi += body;
    return avi;
}

std::string make_wave_pcm() {
    std::string format;
    append_le16(format, 1U);
    append_le16(format, 2U);
    append_le32(format, 48'000U);
    append_le32(format, 192'000U);
    append_le16(format, 4U);
    append_le16(format, 16U);
    const auto fmt = riff_chunk("fmt ", format);
    const auto data = riff_chunk("data", std::string_view("\0\0\0\0", 4U));
    std::string body = "WAVE" + fmt + data;
    std::string wave = "RIFF";
    append_le32(wave, static_cast<std::uint32_t>(body.size()));
    wave += body;
    return wave;
}

std::string ebml_uint(std::uint64_t value) {
    std::string result;
    do {
        result.insert(result.begin(), static_cast<char>(value & 0xFFU));
        value >>= 8U;
    } while (value != 0U);
    return result;
}

std::string ebml_element(std::uint32_t id, std::string_view payload) {
    std::size_t id_bytes = id > 0x00FF'FFFFU ? 4U : (id > 0x0000'FFFFU ? 3U : (id > 0x0000'00FFU ? 2U : 1U));
    std::string result;
    for (std::size_t index = id_bytes; index > 0U; --index) {
        const auto shift = static_cast<unsigned int>((index - 1U) * 8U);
        result.push_back(static_cast<char>((id >> shift) & 0xFFU));
    }
    REQUIRE(payload.size() < 127U);
    result.push_back(static_cast<char>(0x80U | static_cast<std::uint8_t>(payload.size())));
    result.append(payload);
    return result;
}

std::string make_webm_with_one_video_track() {
    const auto header = ebml_element(0x1A45DFA3U, ebml_element(0x4282U, "webm"));
    std::string video;
    video += ebml_element(0xB0U, ebml_uint(640U));
    video += ebml_element(0xBAU, ebml_uint(360U));
    std::string track;
    track += ebml_element(0xD7U, ebml_uint(1U));
    track += ebml_element(0x83U, ebml_uint(1U));
    track += ebml_element(0x86U, "V_VP9");
    track += ebml_element(0x23E383U, ebml_uint(33'333'333U));
    track += ebml_element(0xE0U, video);
    const auto tracks = ebml_element(0x1654AE6BU, ebml_element(0xAEU, track));
    std::string segment{"\x18\x53\x80\x67\xff", 5U}; // Unknown-size Segment, bounded by input end.
    segment += tracks;
    return header + segment;
}

std::string make_webm_with_one_audio_track() {
    const auto header = ebml_element(0x1A45DFA3U, ebml_element(0x4282U, "webm"));
    std::string audio;
    audio += ebml_element(0x9FU, ebml_uint(2U));
    std::string sampling_frequency;
    append_be32(sampling_frequency, 0x473B8000U); // IEEE-754 48,000.0.
    audio += ebml_element(0xB5U, sampling_frequency);
    std::string track;
    track += ebml_element(0xD7U, ebml_uint(1U));
    track += ebml_element(0x83U, ebml_uint(2U));
    track += ebml_element(0x86U, "A_OPUS");
    track += ebml_element(0xE1U, audio);
    const auto tracks = ebml_element(0x1654AE6BU, ebml_element(0xAEU, track));
    std::string segment{"\x18\x53\x80\x67\xff", 5U};
    segment += tracks;
    return header + segment;
}

std::string make_matroska_with_one_h264_track() {
    const auto header = ebml_element(0x1A45DFA3U, ebml_element(0x4282U, "matroska"));
    std::string video;
    video += ebml_element(0xB0U, ebml_uint(1'280U));
    video += ebml_element(0xBAU, ebml_uint(720U));
    std::string track;
    track += ebml_element(0xD7U, ebml_uint(1U));
    track += ebml_element(0x83U, ebml_uint(1U));
    track += ebml_element(0x86U, "V_MPEG4/ISO/AVC");
    track += ebml_element(0x63A2U, std::string_view("\x01\x64\0\x1f\xff\xe0", 6U));
    track += ebml_element(0xE0U, video);
    const auto tracks = ebml_element(0x1654AE6BU, ebml_element(0xAEU, track));
    std::string segment{"\x18\x53\x80\x67\xff", 5U};
    segment += tracks;
    return header + segment;
}

std::uint32_t mpeg_section_crc(std::string_view bytes) {
    std::uint32_t crc = 0xFFFF'FFFFU;
    for (const auto raw : bytes) {
        crc ^= static_cast<std::uint32_t>(static_cast<unsigned char>(raw)) << 24U;
        for (unsigned int bit = 0U; bit < 8U; ++bit)
            crc = (crc & 0x8000'0000U) != 0U ? (crc << 1U) ^ 0x04C1'1DB7U : crc << 1U;
    }
    return crc;
}

void append_mpeg_section_crc(std::string& section) {
    append_be32(section, mpeg_section_crc(section));
}

std::string make_mpeg_ts_packet(std::uint16_t pid, std::string_view section = {}, bool start = true) {
    std::string packet(188U, static_cast<char>(0xFFU));
    packet[0U] = '\x47';
    packet[1U] = static_cast<char>((start ? 0x40U : 0U) | ((pid >> 8U) & 0x1FU));
    packet[2U] = static_cast<char>(pid & 0xFFU);
    packet[3U] = '\x10';
    if (start) packet[4U] = '\0';
    if (section.size() > packet.size() - (start ? 5U : 4U)) return {};
    packet.replace(start ? 5U : 4U, section.size(), section);
    return packet;
}

std::string make_mpeg_transport_psi(std::uint8_t stream_type) {
    std::string pat{"\0\xb0\x0d", 3U};
    append_be16(pat, 1U); // transport_stream_id
    pat.push_back(static_cast<char>(0xC1U));
    pat.push_back('\0');
    pat.push_back('\0');
    append_be16(pat, 1U); // program_number
    pat.push_back(static_cast<char>(0xE1U));
    pat.push_back('\0'); // PMT PID 0x0100
    append_mpeg_section_crc(pat);

    std::string pmt{"\x02\xb0\x12", 3U};
    append_be16(pmt, 1U); // program_number
    pmt.push_back(static_cast<char>(0xC1U));
    pmt.push_back('\0');
    pmt.push_back('\0');
    pmt.push_back(static_cast<char>(0xE1U));
    pmt.push_back('\x01'); // PCR PID 0x0101
    pmt.push_back(static_cast<char>(0xF0U));
    pmt.push_back('\0'); // No program descriptors.
    pmt.push_back(static_cast<char>(stream_type));
    pmt.push_back(static_cast<char>(0xE1U));
    pmt.push_back('\x01');
    pmt.push_back(static_cast<char>(0xF0U));
    pmt.push_back('\0'); // No elementary-stream descriptors.
    append_mpeg_section_crc(pmt);

    return make_mpeg_ts_packet(0U, pat) + make_mpeg_ts_packet(0x0100U, pmt);
}

std::string make_mpeg_transport_stream() {
    return make_mpeg_transport_psi(0x1BU) + make_mpeg_ts_packet(0x1FFFU, {}, false);
}

std::string make_mpeg_ts_payload_packet(std::uint16_t pid, std::string_view payload, bool start = true) {
    std::string packet(188U, static_cast<char>(0xFFU));
    packet[0U] = '\x47';
    packet[1U] = static_cast<char>((start ? 0x40U : 0U) | ((pid >> 8U) & 0x1FU));
    packet[2U] = static_cast<char>(pid & 0xFFU);
    packet[3U] = '\x10';
    if (payload.size() > packet.size() - 4U) return {};
    packet.replace(4U, payload.size(), payload);
    return packet;
}

std::string make_mpeg_transport_stream_with_pes(std::uint8_t stream_type, std::uint8_t pes_stream_id,
                                                std::string_view elementary_payload) {
    std::string pes{"\0\0\x01", 3U};
    pes.push_back(static_cast<char>(pes_stream_id));
    const bool audio_stream = pes_stream_id >= 0xC0U && pes_stream_id <= 0xDFU;
    REQUIRE((!audio_stream || elementary_payload.size() <= 65'532U));
    append_be16(pes, audio_stream
        ? static_cast<std::uint16_t>(3U + elementary_payload.size())
        : 0U); // Audio length is explicit; MPEG video permits an unbounded PES packet.
    pes.push_back(static_cast<char>(0x80U)); // MPEG-2 PES optional-header flags.
    pes.push_back('\0'); // No PTS/DTS flags.
    pes.push_back('\0'); // No optional PES header fields.
    pes.append(elementary_payload);
    return make_mpeg_transport_psi(stream_type) + make_mpeg_ts_payload_packet(0x0101U, pes);
}

MediaCompatibilityReport report_of(const OperationResult<MediaCompatibilityReport>& result) {
    REQUIRE(std::holds_alternative<MediaCompatibilityReport>(result));
    return std::get<MediaCompatibilityReport>(result);
}

OperationError error_of(const OperationResult<MediaCompatibilityReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Media doctor inspects MP4 codec, profile, level, dimensions, and average frame rate") {
    const auto report = report_of(inspect_media_compatibility(make_mp4()));
    CHECK(report.container_kind == MediaContainerKind::iso_base_media);
    REQUIRE(report.tracks.size() == 1U);
    const auto& video = report.tracks.front();
    CHECK(video.kind == MediaStreamKind::video);
    REQUIRE(video.codec.value.has_value());
    CHECK(*video.codec.value == "H.264 / AVC");
    REQUIRE(video.profile.value.has_value());
    CHECK(*video.profile.value == "H.264 High");
    REQUIRE(video.level.value.has_value());
    CHECK(*video.level.value == "3.1");
    CHECK(video.width.value == 1'920U);
    CHECK(video.height.value == 1'080U);
    REQUIRE(video.frame_rate.value.has_value());
    CHECK(video.frame_rate.value->numerator == 60U);
    CHECK(video.frame_rate.value->denominator == 1U);
    CHECK(video.bit_depth.status == MediaFieldStatus::unavailable); // No SPS was present in the sample entry.
    CHECK(report.recommendation.kind == MediaCorrectionKind::no_change);
}

TEST_CASE("Media doctor inspects AAC audio and recommends conversion of only incompatible tracks") {
    const auto report = report_of(inspect_media_compatibility(make_mp4(true)));
    REQUIRE(report.tracks.size() == 2U);
    CHECK(report.tracks[1].kind == MediaStreamKind::audio);
    REQUIRE(report.tracks[1].codec.value.has_value());
    CHECK(*report.tracks[1].codec.value == "AAC / MPEG-4 Audio");
    REQUIRE(report.tracks[1].profile.value.has_value());
    CHECK(*report.tracks[1].profile.value == "AAC Low Complexity (LC)");
    CHECK(report.tracks[1].sample_rate_hz.value == 48'000U);
    CHECK(report.tracks[1].channel_count.value == 2U);
    CHECK(report.tracks[1].audio_layout.value == "stereo");

    MediaCompatibilityOptions webm_target;
    webm_target.target = nudglet::diagnostics::MediaTargetPreset::webm;
    const auto webm = report_of(inspect_media_compatibility(make_mp4(true), webm_target));
    CHECK(webm.recommendation.kind == MediaCorrectionKind::convert_selected_streams);
    REQUIRE(webm.recommendation.affected_track_indexes.size() == 2U);
    CHECK(webm.recommendation.affected_track_indexes[0] == 1U);
    CHECK(webm.recommendation.affected_track_indexes[1] == 2U);
}

TEST_CASE("Media doctor reports AV1 bit depth and chroma plus recognized subtitle formats") {
    const std::string av1_configuration{"\x81\x08\x4c\0", 4U}; // AV1 Main, level 8, 10-bit 4:2:0.
    const auto av1 = report_of(inspect_media_compatibility(
        make_mp4_with_track(make_video_track("av01", "av1C", av1_configuration))));
    REQUIRE(av1.tracks.size() == 1U);
    CHECK(av1.tracks.front().codec.value == "AV1");
    CHECK(av1.tracks.front().profile.value == "AV1 Main");
    CHECK(av1.tracks.front().level.value == "Level 8 Main tier");
    CHECK(av1.tracks.front().bit_depth.value == 10U);
    CHECK(av1.tracks.front().chroma_subsampling.value == "4:2:0");
    CHECK(av1.recommendation.kind == MediaCorrectionKind::convert_selected_streams);

    const auto subtitles = report_of(inspect_media_compatibility(make_mp4_with_track(make_subtitle_track())));
    REQUIRE(subtitles.tracks.size() == 1U);
    CHECK(subtitles.tracks.front().kind == MediaStreamKind::subtitle);
    CHECK(subtitles.tracks.front().subtitle_format.value == "WebVTT");
}

TEST_CASE("Media doctor recommends a remux for compatible AVI video and reads WAVE layout") {
    const auto avi = report_of(inspect_media_compatibility(make_avi_h264()));
    CHECK(avi.container_kind == MediaContainerKind::avi);
    REQUIRE(avi.tracks.size() == 1U);
    CHECK(avi.tracks.front().codec.value == "H.264 / AVC");
    CHECK(avi.tracks.front().frame_rate.value->numerator == 30U);
    CHECK(avi.recommendation.kind == MediaCorrectionKind::remux_container);

    const auto wave = report_of(inspect_media_compatibility(make_wave_pcm()));
    CHECK(wave.container_kind == MediaContainerKind::wave);
    REQUIRE(wave.tracks.size() == 1U);
    CHECK(wave.tracks.front().kind == MediaStreamKind::audio);
    CHECK(wave.tracks.front().codec.value == "PCM");
    CHECK(wave.tracks.front().bit_depth.value == 16U);
    CHECK(wave.tracks.front().audio_layout.value == "stereo");
    CHECK(wave.recommendation.kind == MediaCorrectionKind::convert_selected_streams);
    CHECK(wave.recommendation.affected_track_indexes == std::vector<std::size_t>{1U});
    CHECK(wave.recommendation.container_remux_also_required);
}

TEST_CASE("Media doctor reports bounded WebM video track metadata") {
    const auto webm = make_webm_with_one_video_track();
    const auto report = report_of(inspect_media_compatibility(webm));
    CHECK(report.container_kind == MediaContainerKind::webm);
    CHECK(report.container.value == "WebM");
    CHECK(report.stream_inventory.status == MediaFieldStatus::available);
    REQUIRE(report.tracks.size() == 1U);
    CHECK(report.tracks.front().kind == MediaStreamKind::video);
    CHECK(report.tracks.front().codec.value == "VP9");
    CHECK(report.tracks.front().width.value == 640U);
    CHECK(report.tracks.front().height.value == 360U);
    CHECK(std::abs(report.tracks.front().frame_rate.value->value() - 30.0) < 0.01);
}

TEST_CASE("Media doctor reports bounded WebM audio track metadata") {
    const auto report = report_of(inspect_media_compatibility(make_webm_with_one_audio_track()));
    CHECK(report.container_kind == MediaContainerKind::webm);
    CHECK(report.stream_inventory.status == MediaFieldStatus::available);
    REQUIRE(report.tracks.size() == 1U);
    const auto& audio = report.tracks.front();
    CHECK(audio.kind == MediaStreamKind::audio);
    CHECK(audio.codec.value == "Opus");
    CHECK(audio.sample_rate_hz.value == 48'000U);
    CHECK(audio.channel_count.value == 2U);
}

TEST_CASE("Media doctor interprets supported Matroska AVC codec configuration") {
    const auto report = report_of(inspect_media_compatibility(make_matroska_with_one_h264_track()));
    CHECK(report.container_kind == MediaContainerKind::matroska);
    REQUIRE(report.tracks.size() == 1U);
    const auto& video = report.tracks.front();
    CHECK(video.kind == MediaStreamKind::video);
    CHECK(video.codec.value == "H.264 / AVC");
    CHECK(video.profile.value == "H.264 High");
    CHECK(video.width.value == 1'280U);
    CHECK(video.height.value == 720U);
}

TEST_CASE("Media doctor reads MPEG transport program maps and stream types") {
    const auto report = report_of(inspect_media_compatibility(make_mpeg_transport_stream()));
    CHECK(report.container_kind == MediaContainerKind::mpeg_transport_stream);
    CHECK(report.stream_inventory.status == MediaFieldStatus::available);
    REQUIRE(report.tracks.size() == 1U);
    const auto& video = report.tracks.front();
    CHECK(video.kind == MediaStreamKind::video);
    CHECK(video.codec.value == "H.264 / AVC");
    CHECK(video.transport_stream_program_number == 1U);
    CHECK(video.transport_stream_pid == 0x0101U);
    CHECK(video.width.status == MediaFieldStatus::unavailable);
}

TEST_CASE("Media doctor reads AAC metadata from a bounded MPEG-TS PES sample") {
    const std::string adts_header{"\xff\xf1\x50\x80\x0c\x9f\xfc", 7U};
    const auto bytes = make_mpeg_transport_stream_with_pes(0x0FU, 0xC0U, adts_header);
    const auto report = report_of(inspect_media_compatibility(bytes));

    REQUIRE(report.tracks.size() == 1U);
    const auto& audio = report.tracks.front();
    CHECK(audio.kind == MediaStreamKind::audio);
    CHECK(audio.codec.value == "AAC");
    CHECK(audio.profile.value == "AAC Low Complexity (LC)");
    CHECK(audio.sample_rate_hz.value == 44'100U);
    CHECK(audio.channel_count.value == 2U);
    CHECK(audio.audio_layout.value == "stereo");
}

TEST_CASE("Media doctor reads MPEG-2 video dimensions and frame rate from its sequence header") {
    const std::string sequence_header{"\0\0\x01\xb3\x78\x04\x38\x13", 8U}; // 1920x1080 at 25 fps.
    const auto bytes = make_mpeg_transport_stream_with_pes(0x02U, 0xE0U, sequence_header);
    const auto report = report_of(inspect_media_compatibility(bytes));

    REQUIRE(report.tracks.size() == 1U);
    const auto& video = report.tracks.front();
    CHECK(video.kind == MediaStreamKind::video);
    CHECK(video.codec.value == "MPEG-2 Video");
    CHECK(video.width.value == 1'920U);
    CHECK(video.height.value == 1'080U);
    REQUIRE(video.frame_rate.value.has_value());
    CHECK(video.frame_rate.value->numerator == 25U);
    CHECK(video.frame_rate.value->denominator == 1U);
}

TEST_CASE("Media doctor reads MPEG-1 video dimensions and nominal rate from its sequence header") {
    const std::string sequence_header{"\0\0\x01\xb3\x28\x01\xe0\x13", 8U}; // 640x480 at 25 fps.
    const auto bytes = make_mpeg_transport_stream_with_pes(0x01U, 0xE0U, sequence_header);
    const auto report = report_of(inspect_media_compatibility(bytes));

    REQUIRE(report.tracks.size() == 1U);
    const auto& video = report.tracks.front();
    CHECK(video.kind == MediaStreamKind::video);
    CHECK(video.codec.value == "MPEG-1 Video");
    CHECK(video.width.value == 640U);
    CHECK(video.height.value == 480U);
    REQUIRE(video.frame_rate.value.has_value());
    CHECK(video.frame_rate.value->numerator == 25U);
    CHECK(video.frame_rate.value->denominator == 1U);
}

TEST_CASE("Media doctor rejects malformed MPEG transport PSI and trailing packet bytes") {
    auto invalid_crc = make_mpeg_transport_stream();
    invalid_crc[20U] ^= 1;
    CHECK(error_of(inspect_media_compatibility(invalid_crc)).code == OperationErrorCode::invalid_input);

    auto trailing_byte = make_mpeg_transport_stream();
    trailing_byte.push_back('\0');
    CHECK(error_of(inspect_media_compatibility(trailing_byte)).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Media doctor reports an EBML container without stream metadata as unavailable") {
    const auto header = ebml_element(0x1A45DFA3U, ebml_element(0x4282U, "webm"));
    const std::string segment_header{"\x18\x53\x80\x67\xff", 5U};
    const auto report = report_of(inspect_media_compatibility(header + segment_header));
    CHECK(report.container_kind == MediaContainerKind::webm);
    CHECK(report.stream_inventory.status == MediaFieldStatus::unavailable);
    CHECK(report.tracks.empty());
    CHECK(report.recommendation.kind == MediaCorrectionKind::external_probe_required);
}

TEST_CASE("Media doctor rejects malformed bounds and honors cancellation") {
    const auto malformed = std::string("\0\0\0\x10" "ftyp", 8U);
    CHECK(error_of(inspect_media_compatibility(malformed)).code == OperationErrorCode::invalid_input);

    MediaCompatibilityOptions too_small;
    too_small.maximum_input_bytes = 1U;
    CHECK(error_of(inspect_media_compatibility(make_mp4(), too_small)).code == OperationErrorCode::invalid_input);

    std::stop_source stop;
    stop.request_stop();
    CHECK(error_of(inspect_media_compatibility(make_mp4(), {}, stop.get_token())).code == OperationErrorCode::cancelled);
}

} // namespace
