// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace nudglet::diagnostics {

inline constexpr std::size_t kAudioTranscriberHardMaximumInputBytes = 256U << 20U;
inline constexpr std::size_t kAudioTranscriberHardMaximumOutputBytes = 32U << 20U;
inline constexpr std::size_t kAudioTranscriberHardMaximumTextBytes = 16U << 20U;
inline constexpr std::size_t kAudioTranscriberHardMaximumSegments = 100'000U;
inline constexpr std::size_t kAudioTranscriberHardMaximumIntervals = 100'000U;
inline constexpr std::size_t kAudioTranscriberHardMaximumSpeakers = 1'024U;
inline constexpr std::uint64_t kAudioTranscriberHardMaximumDurationMs = 7ULL * 24ULL * 60ULL * 60ULL * 1'000ULL;

enum class AudioTranscriptionProviderKind { local, external };
enum class AudioTranscriptionOutputFormat { plain_text, srt, webvtt, searchable_json };

struct AudioTranscriptionProviderDisclosure {
    // Stable, non-secret identifier used to bind explicit external-provider consent.
    std::string provider_id;
    std::string display_name;
    AudioTranscriptionProviderKind kind{AudioTranscriptionProviderKind::local};
    // These fields are shown to the caller and included in searchable transcript metadata.
    std::string service_name;
    std::string model_name;
    std::string processing_location;
    std::string retention_statement;
    bool network_access{};
    bool supports_language_selection{};
    bool supports_speaker_separation{};
    std::vector<std::string> supported_media_types;
};

struct AudioTranscriptionInterval {
    std::uint64_t start_ms{};
    std::uint64_t end_ms{};
};

struct AudioTranscriptionSegment {
    std::uint64_t start_ms{};
    std::uint64_t end_ms{};
    std::string text;
    std::optional<std::string> speaker_id;
};

struct AudioTranscriptionProviderRequest {
    // The view is valid only for the synchronous transcribe() call. Providers must not retain it.
    std::string_view audio_bytes;
    std::string_view media_type;
    std::string_view requested_language;
    std::optional<std::uint64_t> duration_ms;
    std::size_t maximum_segments{};
    std::size_t maximum_text_bytes{};
    std::size_t maximum_intervals{};
    std::size_t maximum_speakers{};
    bool request_speaker_separation{};
    std::function<void(double, std::string_view)> report_progress;
};

struct AudioTranscriptionProviderResponse {
    std::optional<std::string> detected_language;
    std::vector<AudioTranscriptionSegment> segments;
    // When provided, these intervals identify audio the provider actually processed, including
    // intervals with no speech. They must be ordered, disjoint, and within the known duration.
    std::vector<AudioTranscriptionInterval> processed_intervals;
    // False is conservative and reports the result as partial even when no duration is known.
    bool transcription_complete{};
};

class AudioTranscriptionProvider {
  public:
    virtual ~AudioTranscriptionProvider() = default;
    [[nodiscard]] virtual const AudioTranscriptionProviderDisclosure& disclosure() const noexcept = 0;
    // Implementations are explicitly installed/configured by the caller. This core never selects
    // a provider, loads a model, opens a socket, or performs network access by itself.
    [[nodiscard]] virtual OperationResult<AudioTranscriptionProviderResponse>
    transcribe(const AudioTranscriptionProviderRequest& request, std::stop_token cancellation) = 0;
};

struct AudioTranscriberOptions {
    std::string media_type;
    std::string language{"auto"};
    AudioTranscriptionOutputFormat output_format{AudioTranscriptionOutputFormat::searchable_json};
    std::optional<std::uint64_t> duration_ms;
    // External processing is denied unless this exactly matches the selected provider_id.
    std::optional<std::string> consented_external_provider_id;
    // Ask the selected provider for speaker labels when it declares separation support.
    // Labels can be approximate and segment-level; providers decide how to estimate them.
    bool request_speaker_separation{};
    std::size_t maximum_input_bytes{64U << 20U};
    std::size_t maximum_output_bytes{16U << 20U};
    std::size_t maximum_text_bytes{8U << 20U};
    std::size_t maximum_segments{50'000U};
    std::size_t maximum_intervals{50'000U};
    std::size_t maximum_speakers{256U};
    std::function<void(double, std::string_view)> report_progress;
};

struct AudioTranscriptionCoverage {
    std::optional<std::uint64_t> duration_ms;
    std::optional<std::uint64_t> covered_ms;
    std::optional<std::uint64_t> uncovered_ms;
    std::optional<double> covered_fraction;
    bool known{};
    bool estimated_from_transcript_segments{};
    bool provider_reported_complete{};
    bool partial{};
};

struct AudioTranscriptionReport {
    std::uint32_t schema_version{1U};
    AudioTranscriptionProviderDisclosure provider;
    std::string requested_language;
    std::optional<std::string> detected_language;
    std::string media_type;
    AudioTranscriptionOutputFormat output_format{AudioTranscriptionOutputFormat::searchable_json};
    std::size_t input_bytes{};
    std::size_t transcript_text_bytes{};
    std::size_t output_bytes{};
    bool speaker_separation_requested{};
    bool speaker_ids_available{};
    bool output_available{};
    std::string formatted_output_utf8;
    AudioTranscriptionCoverage coverage;
    std::vector<AudioTranscriptionSegment> segments;
};

struct AudioTranscriptionSearchHit {
    std::size_t segment_index{}; // zero-based index into AudioTranscriptionReport::segments
    std::uint64_t start_ms{};
    std::uint64_t end_ms{};
    std::optional<std::string> speaker_id;
};

// Runs only a caller-supplied provider adapter on caller-supplied audio bytes. External providers
// require consent bound to the displayed provider_id. Provider errors and exceptions are mapped
// to generic messages so credentials, paths, audio content, and service response bodies are not
// copied into diagnostics. The selected output is rendered in memory and is never written.
[[nodiscard]] OperationResult<AudioTranscriptionReport>
transcribe_audio(std::string_view audio_bytes, AudioTranscriptionProvider* provider,
                 const AudioTranscriberOptions& options = {}, std::stop_token cancellation = {});

// Renders validated transcript segments as UTF-8 plain text, SRT, WebVTT, or searchable JSON.
// A size-limit error returns no truncated output. WebVTT/SRT text is HTML-escaped to keep transcript
// contents from being interpreted as markup by subtitle viewers.
[[nodiscard]] OperationResult<std::string>
render_audio_transcript(const AudioTranscriptionReport& report, AudioTranscriptionOutputFormat format,
                        std::size_t maximum_output_bytes = kAudioTranscriberHardMaximumOutputBytes,
                        std::stop_token cancellation = {});

// Searches segment text using UTF-8 byte-exact substring matching with ASCII case folding. Search
// results contain timings and speaker IDs, never copied transcript text. A zero hit limit is invalid.
[[nodiscard]] OperationResult<std::vector<AudioTranscriptionSearchHit>>
search_audio_transcript(const AudioTranscriptionReport& report, std::string_view query,
                        std::size_t maximum_hits = 1'000U, std::stop_token cancellation = {});

[[nodiscard]] std::string_view to_string(AudioTranscriptionProviderKind kind) noexcept;
[[nodiscard]] std::string_view to_string(AudioTranscriptionOutputFormat format) noexcept;

} // namespace nudglet::diagnostics
