// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/audio_transcriber.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::uint64_t kWhisperCppHardMaximumModelBytes = 8ULL << 30U;
inline constexpr std::size_t kWhisperCppHardMaximumDecodedAudioBytes = 256U << 20U;
inline constexpr std::uint64_t kWhisperCppHardMaximumDurationMs = 60ULL * 60ULL * 1'000ULL;
inline constexpr std::uint32_t kWhisperCppHardMaximumThreads = 64U;

struct WhisperCppAudioTranscriptionProviderOptions {
    // The caller must select an already present local ggml Whisper model. The adapter never
    // downloads a model and never resolves URLs.
    std::filesystem::path model_path;
    std::uint64_t maximum_model_bytes{4ULL << 30U};
    std::size_t maximum_decoded_audio_bytes{192U << 20U};
    std::uint64_t maximum_duration_ms{30ULL * 60ULL * 1'000ULL};
    std::uint32_t thread_count{4U};
};

class WhisperCppAudioTranscriptionProvider final : public AudioTranscriptionProvider {
  public:
    explicit WhisperCppAudioTranscriptionProvider(WhisperCppAudioTranscriptionProviderOptions options);

    [[nodiscard]] const AudioTranscriptionProviderDisclosure& disclosure() const noexcept override;
    [[nodiscard]] OperationResult<AudioTranscriptionProviderResponse>
    transcribe(const AudioTranscriptionProviderRequest& request, std::stop_token cancellation) override;

  private:
    WhisperCppAudioTranscriptionProviderOptions options_;
    AudioTranscriptionProviderDisclosure disclosure_;
};

[[nodiscard]] bool whisper_cpp_backend_available() noexcept;

// Returns unsupported when Nudglet was built without the optional whisper.cpp package. When
// available, validates the explicitly selected local model path and bounded runtime options.
[[nodiscard]] OperationResult<std::unique_ptr<WhisperCppAudioTranscriptionProvider>>
make_whisper_cpp_audio_transcription_provider(
    WhisperCppAudioTranscriptionProviderOptions options);

} // namespace nudglet::diagnostics
