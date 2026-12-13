// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_transcriber.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

namespace {

using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::AudioTranscriberOptions;
using nudglet::diagnostics::AudioTranscriptionOutputFormat;
using nudglet::diagnostics::AudioTranscriptionProvider;
using nudglet::diagnostics::AudioTranscriptionProviderDisclosure;
using nudglet::diagnostics::AudioTranscriptionProviderKind;
using nudglet::diagnostics::AudioTranscriptionProviderRequest;
using nudglet::diagnostics::AudioTranscriptionProviderResponse;
using nudglet::diagnostics::AudioTranscriptionReport;
using nudglet::diagnostics::AudioTranscriptionSegment;
using nudglet::diagnostics::render_audio_transcript;
using nudglet::diagnostics::search_audio_transcript;
using nudglet::diagnostics::transcribe_audio;

class MockProvider final : public AudioTranscriptionProvider {
  public:
    AudioTranscriptionProviderDisclosure details{
        "local-whisper", "Local Whisper", AudioTranscriptionProviderKind::local, "Local engine", "whisper-small",
        "This device", "Audio is processed in memory and is not retained.", false, true, true,
        {"audio/wav", "audio/flac"}};
    OperationResult<AudioTranscriptionProviderResponse> next_result{AudioTranscriptionProviderResponse{}};
    std::size_t call_count{};
    bool saw_stop_token{};
    bool saw_speaker_separation_request{};
    bool throw_on_call{};

    [[nodiscard]] const AudioTranscriptionProviderDisclosure& disclosure() const noexcept override {
        return details;
    }

    [[nodiscard]] OperationResult<AudioTranscriptionProviderResponse>
    transcribe(const AudioTranscriptionProviderRequest& request, std::stop_token cancellation) override {
        ++call_count;
        saw_stop_token = cancellation.stop_possible();
        saw_speaker_separation_request = request.request_speaker_separation;
        if (throw_on_call) {
            throw std::runtime_error("provider response contains a credential");
        }
        REQUIRE(request.media_type == "audio/wav");
        REQUIRE(request.requested_language == "en-US");
        REQUIRE(request.audio_bytes == "mock audio bytes");
        return std::move(next_result);
    }
};

const AudioTranscriptionReport& report_of(const OperationResult<AudioTranscriptionReport>& result) {
    REQUIRE(std::holds_alternative<AudioTranscriptionReport>(result));
    return std::get<AudioTranscriptionReport>(result);
}

const OperationError& error_of(const auto& result) {
    REQUIRE(std::holds_alternative<OperationError>(result));
    return std::get<OperationError>(result);
}

AudioTranscriptionProviderResponse sample_response() {
    AudioTranscriptionProviderResponse response;
    response.detected_language = "en-US";
    response.segments = {{1'200U, 2'000U, "Hello <world> & everyone", "speaker-1"},
                         {0U, 900U, "Good morning", "speaker-1"}};
    response.processed_intervals = {{0U, 5'000U}};
    response.transcription_complete = true;
    return response;
}

AudioTranscriberOptions valid_options() {
    AudioTranscriberOptions options;
    options.media_type = "audio/wav";
    options.language = "en-US";
    options.duration_ms = 5'000U;
    options.output_format = AudioTranscriptionOutputFormat::searchable_json;
    return options;
}

} // namespace

TEST_CASE("Audio transcriber invokes an explicitly supplied local provider and preserves metadata") {
    MockProvider provider;
    provider.next_result = sample_response();
    const auto options = valid_options();
    const auto result = transcribe_audio("mock audio bytes", &provider, options);
    const auto& report = report_of(result);

    CHECK(provider.call_count == 1U);
    CHECK(report.provider.provider_id == "local-whisper");
    CHECK(report.provider.kind == AudioTranscriptionProviderKind::local);
    CHECK_FALSE(report.provider.network_access);
    CHECK_FALSE(report.speaker_separation_requested);
    CHECK(report.requested_language == "en-US");
    REQUIRE(report.detected_language.has_value());
    CHECK(*report.detected_language == "en-US");
    CHECK(report.segments.size() == 2U);
    CHECK(report.segments[0].start_ms == 0U);
    CHECK(report.segments[1].start_ms == 1'200U);
    CHECK(report.speaker_ids_available);
    CHECK(report.output_available);
    CHECK(report.output_bytes == report.formatted_output_utf8.size());
    CHECK(report.coverage.known);
    CHECK_FALSE(report.coverage.partial);
    REQUIRE(report.coverage.covered_ms.has_value());
    CHECK(*report.coverage.covered_ms == 5'000U);
    REQUIRE(report.coverage.covered_fraction.has_value());
    CHECK(*report.coverage.covered_fraction == 1.0);
}

TEST_CASE("Audio transcriber requests acoustic speaker grouping only from providers that declare it") {
    MockProvider provider;
    provider.next_result = sample_response();
    auto options = valid_options();
    options.request_speaker_separation = true;

    provider.details.supports_speaker_separation = false;
    const auto unsupported = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(unsupported).code == OperationErrorCode::unsupported);
    CHECK(provider.call_count == 0U);

    provider.details.supports_speaker_separation = true;
    const auto supported = transcribe_audio("mock audio bytes", &provider, options);
    const auto& report = report_of(supported);
    CHECK(provider.call_count == 1U);
    CHECK(provider.saw_speaker_separation_request);
    CHECK(report.speaker_separation_requested);
    CHECK(report.speaker_ids_available);
    CHECK(report.formatted_output_utf8.find("\"speaker_separation_requested\":true") != std::string::npos);
}

TEST_CASE("Audio transcriber renders plain text, SRT, WebVTT, and searchable JSON") {
    MockProvider provider;
    provider.next_result = sample_response();
    auto options = valid_options();

    options.output_format = AudioTranscriptionOutputFormat::plain_text;
    const auto plain_result = transcribe_audio("mock audio bytes", &provider, options);
    const auto& report = report_of(plain_result);
    CHECK(report.formatted_output_utf8 == "[speaker-1]: Good morning\n[speaker-1]: Hello <world> & everyone\n");

    const auto srt_result = render_audio_transcript(report, AudioTranscriptionOutputFormat::srt);
    REQUIRE(std::holds_alternative<std::string>(srt_result));
    CHECK(std::get<std::string>(srt_result).find("00:00:00,000 --> 00:00:00,900") != std::string::npos);
    CHECK(std::get<std::string>(srt_result).find("Hello &lt;world&gt; &amp; everyone") != std::string::npos);

    const auto vtt_result = render_audio_transcript(report, AudioTranscriptionOutputFormat::webvtt);
    REQUIRE(std::holds_alternative<std::string>(vtt_result));
    CHECK(std::get<std::string>(vtt_result).starts_with("WEBVTT\r\n\r\n"));
    CHECK(std::get<std::string>(vtt_result).find("00:00:01.200 --> 00:00:02.000") != std::string::npos);

    const auto json_result = render_audio_transcript(report, AudioTranscriptionOutputFormat::searchable_json);
    REQUIRE(std::holds_alternative<std::string>(json_result));
    CHECK(std::get<std::string>(json_result).find("\"searchable\":true") != std::string::npos);
    CHECK(std::get<std::string>(json_result).find("\"retention_statement\":\"Audio is processed in memory") !=
          std::string::npos);
    CHECK(std::get<std::string>(json_result).find("Hello <world> & everyone") != std::string::npos);
}

TEST_CASE("Audio transcriber requires provider-specific consent before sending audio externally") {
    MockProvider provider;
    provider.details.provider_id = "configured-cloud";
    provider.details.display_name = "Configured Cloud ASR";
    provider.details.kind = AudioTranscriptionProviderKind::external;
    provider.details.service_name = "Configured service";
    provider.details.model_name = "configured-model";
    provider.details.processing_location = "Provider cloud";
    provider.details.retention_statement = "Retention follows the caller's provider contract.";
    provider.details.network_access = true;
    provider.next_result = sample_response();
    auto options = valid_options();

    const auto denied = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(denied).code == OperationErrorCode::permission_denied);
    CHECK(error_of(denied).message.find("mock audio") == std::string::npos);
    CHECK(provider.call_count == 0U);

    options.consented_external_provider_id = "different-provider";
    const auto mismatched = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(mismatched).code == OperationErrorCode::permission_denied);
    CHECK(provider.call_count == 0U);

    options.consented_external_provider_id = "configured-cloud";
    const auto allowed = transcribe_audio("mock audio bytes", &provider, options);
    const auto& report = report_of(allowed);
    CHECK(provider.call_count == 1U);
    CHECK(report.provider.network_access);
    CHECK(report.provider.kind == AudioTranscriptionProviderKind::external);
}

TEST_CASE("Audio transcriber reports unsupported providers and unsupported media types explicitly") {
    const auto missing = transcribe_audio("mock audio bytes", nullptr, valid_options());
    CHECK(error_of(missing).code == OperationErrorCode::unsupported);

    MockProvider provider;
    auto options = valid_options();
    options.media_type = "audio/ogg";
    const auto unsupported = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(unsupported).code == OperationErrorCode::unsupported);
    CHECK(provider.call_count == 0U);

    options.media_type = "application/octet-stream";
    const auto invalid_media = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(invalid_media).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Audio transcriber reports estimated and partial processing coverage") {
    MockProvider provider;
    auto response = sample_response();
    response.processed_intervals.clear();
    response.transcription_complete = false;
    provider.next_result = std::move(response);
    const auto result = transcribe_audio("mock audio bytes", &provider, valid_options());
    const auto& report = report_of(result);

    CHECK(report.coverage.estimated_from_transcript_segments);
    CHECK_FALSE(report.coverage.known);
    CHECK(report.coverage.partial);
    REQUIRE(report.coverage.covered_ms.has_value());
    CHECK(*report.coverage.covered_ms == 1'700U);
    REQUIRE(report.coverage.uncovered_ms.has_value());
    CHECK(*report.coverage.uncovered_ms == 3'300U);
}

TEST_CASE("Audio transcriber sanitizes provider errors and thrown exceptions") {
    MockProvider provider;
    provider.next_result = OperationError{OperationErrorCode::io_error,
                                          "secret token /private/audio.wav private transcript"};
    const auto provider_error = transcribe_audio("mock audio bytes", &provider, valid_options());
    CHECK(error_of(provider_error).code == OperationErrorCode::io_error);
    CHECK(error_of(provider_error).message.find("secret") == std::string::npos);
    CHECK(error_of(provider_error).message.find("audio.wav") == std::string::npos);

    provider.throw_on_call = true;
    const auto thrown = transcribe_audio("mock audio bytes", &provider, valid_options());
    CHECK(error_of(thrown).code == OperationErrorCode::internal_error);
    CHECK(error_of(thrown).message.find("credential") == std::string::npos);
}

TEST_CASE("Audio transcriber rejects malformed provider data and enforces output bounds") {
    MockProvider provider;
    auto malformed = sample_response();
    malformed.segments.front().end_ms = malformed.segments.front().start_ms;
    provider.next_result = std::move(malformed);
    const auto bad_time = transcribe_audio("mock audio bytes", &provider, valid_options());
    CHECK(error_of(bad_time).code == OperationErrorCode::unsupported);

    provider.next_result = sample_response();
    auto options = valid_options();
    options.maximum_output_bytes = 32U;
    const auto too_large = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(too_large).code == OperationErrorCode::invalid_input);
    CHECK(error_of(too_large).message.find("Hello") == std::string::npos);

    options.maximum_input_bytes = 4U;
    const auto oversized_input = transcribe_audio("mock audio bytes", &provider, options);
    CHECK(error_of(oversized_input).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Audio transcriber honors pre-cancellation without invoking a provider") {
    MockProvider provider;
    std::stop_source source;
    source.request_stop();
    const auto result = transcribe_audio("mock audio bytes", &provider, valid_options(), source.get_token());
    CHECK(error_of(result).code == OperationErrorCode::cancelled);
    CHECK(provider.call_count == 0U);
}

TEST_CASE("Audio transcript search returns bounded timestamped hits without copying transcript text") {
    MockProvider provider;
    provider.next_result = sample_response();
    const auto result = transcribe_audio("mock audio bytes", &provider, valid_options());
    const auto& report = report_of(result);

    const auto hits_result = search_audio_transcript(report, "HELLO <WORLD>");
    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::AudioTranscriptionSearchHit>>(hits_result));
    const auto& hits = std::get<std::vector<nudglet::diagnostics::AudioTranscriptionSearchHit>>(hits_result);
    REQUIRE(hits.size() == 1U);
    CHECK(hits.front().segment_index == 1U);
    CHECK(hits.front().start_ms == 1'200U);
    CHECK(hits.front().end_ms == 2'000U);
    REQUIRE(hits.front().speaker_id.has_value());
    CHECK(*hits.front().speaker_id == "speaker-1");

    const auto invalid_query = search_audio_transcript(report, "", 1U);
    CHECK(error_of(invalid_query).code == OperationErrorCode::invalid_input);
    const auto invalid_hit_limit = search_audio_transcript(report, "hello", 0U);
    CHECK(error_of(invalid_hit_limit).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Audio transcriber preserves UTF-8 transcript content in searchable JSON and search") {
    MockProvider provider;
    auto response = sample_response();
    response.segments = {{0U, 900U, "你好世界", "speaker-A"}};
    response.processed_intervals = {{0U, 5'000U}};
    provider.next_result = std::move(response);
    const auto report_result = transcribe_audio("mock audio bytes", &provider, valid_options());
    const auto& report = report_of(report_result);

    CHECK(report.formatted_output_utf8.find("你好世界") != std::string::npos);
    const auto hits_result = search_audio_transcript(report, "你好");
    REQUIRE(std::holds_alternative<std::vector<nudglet::diagnostics::AudioTranscriptionSearchHit>>(hits_result));
    CHECK(std::get<std::vector<nudglet::diagnostics::AudioTranscriptionSearchHit>>(hits_result).size() == 1U);
}

TEST_CASE("Audio transcriber rejects unsafe disclosure claims and requires declared language support") {
    MockProvider provider;
    provider.details.network_access = true;
    const auto false_local_claim = transcribe_audio("mock audio bytes", &provider, valid_options());
    CHECK(error_of(false_local_claim).code == OperationErrorCode::unsupported);
    CHECK(provider.call_count == 0U);

    provider.details.network_access = false;
    provider.details.supports_language_selection = false;
    const auto language_not_supported = transcribe_audio("mock audio bytes", &provider, valid_options());
    CHECK(error_of(language_not_supported).code == OperationErrorCode::unsupported);
    CHECK(provider.call_count == 0U);
}

