// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/loudness_clipping_auditor.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <span>
#include <stop_token>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::LoudnessChannelLayout;
using nudglet::diagnostics::LoudnessClippingAuditorReport;
using nudglet::diagnostics::LoudnessPcmView;
using nudglet::diagnostics::LoudnessSampleFormat;
using nudglet::diagnostics::audit_loudness_and_clipping;

void append_u16_le(std::vector<std::byte>& bytes, std::uint16_t value) {
    bytes.push_back(static_cast<std::byte>(value & 0xFFU));
    bytes.push_back(static_cast<std::byte>((value >> 8U) & 0xFFU));
}

void append_u32_le(std::vector<std::byte>& bytes, std::uint32_t value) {
    for (unsigned int shift = 0U; shift < 32U; shift += 8U) {
        bytes.push_back(static_cast<std::byte>((value >> shift) & 0xFFU));
    }
}

void append_i16_le(std::vector<std::byte>& bytes, std::int16_t value) {
    append_u16_le(bytes, std::bit_cast<std::uint16_t>(value));
}

void append_float_le(std::vector<std::byte>& bytes, float value) {
    append_u32_le(bytes, std::bit_cast<std::uint32_t>(value));
}

LoudnessClippingAuditorReport report_of(const OperationResult<LoudnessClippingAuditorReport>& result) {
    REQUIRE(std::holds_alternative<LoudnessClippingAuditorReport>(result));
    return std::get<LoudnessClippingAuditorReport>(result);
}

OperationError error_of(const OperationResult<LoudnessClippingAuditorReport>& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

TEST_CASE("Loudness auditor measures PCM peaks, gated loudness, and exact window coverage") {
    constexpr std::uint32_t sample_rate = 48'000U;
    constexpr std::uint64_t frames = sample_rate;
    std::vector<std::byte> pcm;
    pcm.reserve(static_cast<std::size_t>(frames) * 4U);
    for (std::uint64_t frame = 0U; frame < frames; ++frame) {
        const double phase = 2.0 * 3.14159265358979323846 * 1'000.0 *
                             static_cast<double>(frame) / static_cast<double>(sample_rate);
        const auto sample = static_cast<std::int16_t>(std::lround(std::sin(phase) * 3'276.7));
        append_i16_le(pcm, sample);
        append_i16_le(pcm, sample);
    }
    const LoudnessPcmView input{std::span<const std::byte>(pcm), LoudnessSampleFormat::pcm_s16_le,
                                LoudnessChannelLayout::stereo, sample_rate, frames};
    const auto report = report_of(audit_loudness_and_clipping(input));

    CHECK(report.sample_bytes == pcm.size());
    CHECK(report.channels.size() == 2U);
    CHECK(report.channels[0].channel_name == "L");
    CHECK(report.channels[1].channel_name == "R");
    CHECK(report.sample_peak_dbfs == Catch::Approx(-20.0).margin(0.02));
    CHECK(report.true_peak_dbtp >= report.sample_peak_dbfs);
    REQUIRE(report.integrated_loudness_lufs.has_value());
    // BS.1770 K-weighting adds about 0.69 dB at 1 kHz; a stereo 1 kHz sine at -20 dBFS
    // peak therefore measures near -20.0 LUFS (-23.01 dBFS RMS + 3.01 channel sum + 0.69 - 0.69).
    CHECK(*report.integrated_loudness_lufs == Catch::Approx(-20.0).margin(0.5));
    REQUIRE(report.channel_rms_spread_db.has_value());
    CHECK(*report.channel_rms_spread_db == Catch::Approx(0.0).margin(0.001));
    CHECK(report.integrated_loudness_block_count == 7U);
    CHECK(report.integrated_loudness_covered_frames == frames);
    CHECK(report.integrated_loudness_trailing_uncovered_frames == 0U);
    CHECK(report.integrated_loudness_coverage_complete);
    CHECK(report.loudness_range_block_count == 0U);
    CHECK_FALSE(report.loudness_range_lu.has_value());
    CHECK_FALSE(report.loudness_range_coverage_complete);
    CHECK(report.true_peak_192khz_grid_met);
    CHECK_FALSE(report.clipping_likely);
}

TEST_CASE("Loudness range follows the EBU three-second, gated percentile measure") {
    constexpr std::uint32_t sample_rate = 8'000U;
    constexpr std::uint64_t frames = sample_rate * 8U;
    std::vector<std::byte> pcm;
    pcm.reserve(static_cast<std::size_t>(frames) * 2U);
    for (std::uint64_t frame = 0U; frame < frames; ++frame) {
        const double amplitude = frame < frames / 2U ? 0.1 : 0.0316227766;
        const double phase = 2.0 * 3.14159265358979323846 * 1'000.0 *
                             static_cast<double>(frame) / static_cast<double>(sample_rate);
        const auto sample = static_cast<std::int16_t>(std::lround(std::sin(phase) * amplitude * 32'767.0));
        append_i16_le(pcm, sample);
    }
    const LoudnessPcmView input{std::span<const std::byte>(pcm), LoudnessSampleFormat::pcm_s16_le,
                                LoudnessChannelLayout::mono, sample_rate, frames};
    const auto report = report_of(audit_loudness_and_clipping(input));

    REQUIRE(report.loudness_range_lu.has_value());
    CHECK(*report.loudness_range_lu == Catch::Approx(10.0).margin(1.0));
    CHECK(report.loudness_range_block_count == 51U);
    CHECK(report.loudness_range_covered_frames == frames);
    CHECK(report.loudness_range_trailing_uncovered_frames == 0U);
    CHECK(report.loudness_range_coverage_complete);
    CHECK_FALSE(report.true_peak_192khz_grid_met);
    CHECK_FALSE(report.channel_rms_spread_db.has_value());
}

TEST_CASE("Auditor counts full-scale endpoints and sustained clipping evidence") {
    std::vector<std::byte> pcm;
    append_i16_le(pcm, std::numeric_limits<std::int16_t>::min());
    append_i16_le(pcm, std::numeric_limits<std::int16_t>::min());
    append_i16_le(pcm, std::numeric_limits<std::int16_t>::min());
    append_i16_le(pcm, 0);
    append_i16_le(pcm, std::numeric_limits<std::int16_t>::max());
    append_i16_le(pcm, std::numeric_limits<std::int16_t>::max());
    const LoudnessPcmView input{std::span<const std::byte>(pcm), LoudnessSampleFormat::pcm_s16_le,
                                LoudnessChannelLayout::mono, 8'000U, 6U};
    const auto report = report_of(audit_loudness_and_clipping(input));

    CHECK(report.full_scale_sample_count == 5U);
    CHECK(report.over_full_scale_sample_count == 0U);
    CHECK(report.full_scale_plateau_count == 1U);
    CHECK(report.clipping_likely);
    CHECK(report.sample_peak_dbfs == Catch::Approx(0.0).margin(0.001));
    CHECK_FALSE(report.integrated_loudness_lufs.has_value());
    CHECK_FALSE(report.integrated_loudness_coverage_complete);
}

TEST_CASE("Auditor excludes LFE from loudness while retaining it for peak and over-range reports") {
    constexpr std::uint32_t sample_rate = 8'000U;
    constexpr std::uint64_t frames = sample_rate;
    std::vector<std::byte> pcm;
    pcm.reserve(static_cast<std::size_t>(frames) * 8U);
    for (std::uint64_t frame = 0U; frame < frames; ++frame) {
        append_float_le(pcm, 0.0F); // L
        append_float_le(pcm, 0.0F); // R
        append_float_le(pcm, 0.0F); // C
        append_float_le(pcm, frame % 2U == 0U ? 1.25F : -1.25F); // LFE
    }
    const LoudnessPcmView input{std::span<const std::byte>(pcm), LoudnessSampleFormat::float32_le,
                                LoudnessChannelLayout::surround_3_1, sample_rate, frames};
    const auto report = report_of(audit_loudness_and_clipping(input));

    REQUIRE(report.channels.size() == 4U);
    CHECK(report.channels[3].channel_name == "LFE");
    CHECK(report.channels[3].over_full_scale_sample_count == frames);
    CHECK(report.over_full_scale_sample_count == frames);
    CHECK(report.clipping_likely);
    CHECK(report.sample_peak_dbfs == Catch::Approx(20.0 * std::log10(1.25)).margin(0.001));
    CHECK_FALSE(report.integrated_loudness_lufs.has_value());
}

TEST_CASE("Auditor rejects inconsistent or unsafe PCM and honors cancellation and byte limits") {
    std::vector<std::byte> pcm;
    append_float_le(pcm, 0.5F);
    const LoudnessPcmView good{std::span<const std::byte>(pcm), LoudnessSampleFormat::float32_le,
                               LoudnessChannelLayout::mono, 8'000U, 1U};

    auto mismatch = good;
    mismatch.frame_count = 2U;
    CHECK(error_of(audit_loudness_and_clipping(mismatch)).code == OperationErrorCode::invalid_input);

    auto bad_rate = good;
    bad_rate.sample_rate_hz = 7'999U;
    CHECK(error_of(audit_loudness_and_clipping(bad_rate)).code == OperationErrorCode::invalid_input);

    auto invalid_format = good;
    invalid_format.sample_format = static_cast<LoudnessSampleFormat>(255);
    CHECK(error_of(audit_loudness_and_clipping(invalid_format)).code == OperationErrorCode::unsupported);

    std::vector<std::byte> non_finite;
    append_u32_le(non_finite, 0x7FC0'0000U);
    const LoudnessPcmView nan_input{std::span<const std::byte>(non_finite), LoudnessSampleFormat::float32_le,
                                    LoudnessChannelLayout::mono, 8'000U, 1U};
    CHECK(error_of(audit_loudness_and_clipping(nan_input)).code == OperationErrorCode::invalid_input);

    std::vector<std::byte> over_range;
    append_float_le(over_range, 17.0F);
    const LoudnessPcmView excessive_input{std::span<const std::byte>(over_range), LoudnessSampleFormat::float32_le,
                                          LoudnessChannelLayout::mono, 8'000U, 1U};
    CHECK(error_of(audit_loudness_and_clipping(excessive_input)).code == OperationErrorCode::invalid_input);

    nudglet::diagnostics::LoudnessClippingAuditorOptions tiny_limit;
    tiny_limit.maximum_input_bytes = 0U;
    CHECK(error_of(audit_loudness_and_clipping(good, tiny_limit)).code == OperationErrorCode::invalid_input);

    std::stop_source cancellation;
    cancellation.request_stop();
    CHECK(error_of(audit_loudness_and_clipping(good, {}, cancellation.get_token())).code ==
          OperationErrorCode::cancelled);
}

} // namespace
