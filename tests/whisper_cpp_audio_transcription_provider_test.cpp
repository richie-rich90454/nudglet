// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/whisper_cpp_audio_transcription_provider.h"

#include <catch2/catch_test_macros.hpp>

#include <cstddef>
#include <cstdint>
#include <stop_token>
#include <string>
#include <variant>

namespace {

using namespace nudglet;
using namespace nudglet::diagnostics;

TEST_CASE("Whisper.cpp provider discloses local segment-level acoustic speaker grouping") {
    WhisperCppAudioTranscriptionProvider provider({});
    const auto& disclosure = provider.disclosure();

    REQUIRE(disclosure.provider_id == "whisper-cpp-local");
    REQUIRE(disclosure.kind == AudioTranscriptionProviderKind::local);
    REQUIRE_FALSE(disclosure.network_access);
    REQUIRE(disclosure.supports_speaker_separation);
    REQUIRE(disclosure.retention_statement.find("processed in memory") != std::string::npos);
    REQUIRE_FALSE(disclosure.supported_media_types.empty());
    REQUIRE(disclosure.retention_statement.find("not retained") != std::string::npos);
}

TEST_CASE("Whisper.cpp factory fails closed when optional engine or selected model is absent") {
    WhisperCppAudioTranscriptionProviderOptions options;
    options.model_path = "audio-transcriber-test-missing-model.bin";
    const auto result = make_whisper_cpp_audio_transcription_provider(options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    const auto& error = std::get<OperationError>(result);
    if (!whisper_cpp_backend_available()) {
        REQUIRE(error.code == OperationErrorCode::unsupported);
        REQUIRE(error.message.find("unavailable in this build") != std::string::npos);
    } else {
        REQUIRE(error.code == OperationErrorCode::invalid_input);
        REQUIRE(error.message.find(options.model_path.string()) == std::string::npos);
    }
}

TEST_CASE("Whisper.cpp provider does not echo a selected model path in its errors") {
    WhisperCppAudioTranscriptionProviderOptions options;
    options.model_path = "private-model-directory/secret-model.bin";
    WhisperCppAudioTranscriptionProvider provider(options);
    const AudioTranscriptionProviderRequest request{
        .audio_bytes = "audio", .media_type = "audio/wav", .requested_language = "auto",
        .duration_ms = std::nullopt, .maximum_segments = 10U, .maximum_text_bytes = 1024U,
        .maximum_intervals = 10U, .maximum_speakers = 10U};
    const auto result = provider.transcribe(request, std::stop_token{});
    REQUIRE(std::holds_alternative<OperationError>(result));
    const auto& error = std::get<OperationError>(result);
    REQUIRE(error.message.find("secret-model.bin") == std::string::npos);
    REQUIRE(error.message.find("private-model-directory") == std::string::npos);
    if (!whisper_cpp_backend_available()) {
        REQUIRE(error.code == OperationErrorCode::unsupported);
    } else {
        REQUIRE(error.code == OperationErrorCode::not_found);
    }
}

TEST_CASE("Whisper.cpp adapter enforces hard resource bounds") {
    if (!whisper_cpp_backend_available()) {
        SUCCEED("The optional engine is absent; its factory reports unsupported before model configuration.");
        return;
    }
    WhisperCppAudioTranscriptionProviderOptions options;
    options.model_path = "audio-transcriber-test-missing-model.bin";
    options.maximum_decoded_audio_bytes = kWhisperCppHardMaximumDecodedAudioBytes + 1U;
    const auto result = make_whisper_cpp_audio_transcription_provider(options);
    REQUIRE(std::holds_alternative<OperationError>(result));
    REQUIRE(std::get<OperationError>(result).code == OperationErrorCode::invalid_input);
}

TEST_CASE("Whisper.cpp adapter honors cancellation before touching the selected model") {
    WhisperCppAudioTranscriptionProvider provider({});
    const AudioTranscriptionProviderRequest request{
        .audio_bytes = "selected audio", .media_type = "audio/wav", .requested_language = "auto",
        .duration_ms = std::nullopt, .maximum_segments = 10U, .maximum_text_bytes = 1024U,
        .maximum_intervals = 10U, .maximum_speakers = 10U};
    std::stop_source cancellation;
    cancellation.request_stop();

    const auto result = provider.transcribe(request, cancellation.get_token());
    REQUIRE(std::holds_alternative<OperationError>(result));
    CHECK(std::get<OperationError>(result).code == OperationErrorCode::cancelled);
}

} // namespace
