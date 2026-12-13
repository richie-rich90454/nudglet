// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/audio_transcriber.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <stop_token>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::diagnostics {
namespace {

constexpr std::size_t kMaximumProviderMediaTypes = 64U;
constexpr std::size_t kMaximumDisclosureFieldBytes = 512U;
constexpr std::size_t kMaximumLanguageBytes = 64U;
constexpr std::size_t kMaximumSpeakerIdBytes = 64U;
constexpr std::size_t kMaximumSearchQueryBytes = 4U << 10U;
constexpr std::size_t kMaximumSearchHits = 10'000U;

[[nodiscard]] OperationError error(OperationErrorCode code, std::string message) {
    return {code, std::move(message)};
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index = 0U;
    while (index < value.size()) {
        const auto lead = static_cast<unsigned char>(value[index]);
        if (lead <= 0x7fU) {
            ++index;
            continue;
        }
        std::size_t count = 0U;
        std::uint32_t code_point = 0U;
        if (lead >= 0xc2U && lead <= 0xdfU) {
            count = 2U;
            code_point = static_cast<std::uint32_t>(lead & 0x1fU);
        } else if (lead >= 0xe0U && lead <= 0xefU) {
            count = 3U;
            code_point = static_cast<std::uint32_t>(lead & 0x0fU);
        } else if (lead >= 0xf0U && lead <= 0xf4U) {
            count = 4U;
            code_point = static_cast<std::uint32_t>(lead & 0x07U);
        } else {
            return false;
        }
        if (count > value.size() - index) {
            return false;
        }
        for (std::size_t offset = 1U; offset < count; ++offset) {
            const auto continuation = static_cast<unsigned char>(value[index + offset]);
            if ((continuation & 0xc0U) != 0x80U) {
                return false;
            }
            code_point = (code_point << 6U) | static_cast<std::uint32_t>(continuation & 0x3fU);
        }
        if ((count == 3U && code_point < 0x800U) || (count == 4U && code_point < 0x10000U) ||
            (code_point >= 0xd800U && code_point <= 0xdfffU) || code_point > 0x10ffffU) {
            return false;
        }
        index += count;
    }
    return true;
}

[[nodiscard]] bool valid_display_text(std::string_view value, std::size_t maximum_bytes,
                                      bool allow_line_breaks = false) noexcept {
    if (value.size() > maximum_bytes || !valid_utf8(value)) {
        return false;
    }
    for (const unsigned char byte : value) {
        if (byte == 0x7fU || (byte < 0x20U && byte != '\t' &&
                             !(allow_line_breaks && (byte == '\r' || byte == '\n')))) {
            return false;
        }
    }
    return true;
}

[[nodiscard]] bool ascii_alphanumeric(char value) noexcept {
    return (value >= 'a' && value <= 'z') || (value >= 'A' && value <= 'Z') ||
           (value >= '0' && value <= '9');
}

[[nodiscard]] bool valid_identifier(std::string_view value, std::size_t maximum_bytes) noexcept {
    if (value.empty() || value.size() > maximum_bytes || !ascii_alphanumeric(value.front())) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char byte) {
        return ascii_alphanumeric(byte) || byte == '.' || byte == '_' || byte == '-';
    });
}

[[nodiscard]] char ascii_lower(char value) noexcept {
    if (value >= 'A' && value <= 'Z') {
        return static_cast<char>(value - 'A' + 'a');
    }
    return value;
}

[[nodiscard]] std::string lower_ascii(std::string_view value) {
    std::string lowered(value);
    std::transform(lowered.begin(), lowered.end(), lowered.begin(), ascii_lower);
    return lowered;
}

[[nodiscard]] bool valid_media_type(std::string_view value) noexcept {
    if (value.size() < 7U || value.size() > 128U ||
        ascii_lower(value[0U]) != 'a' || ascii_lower(value[1U]) != 'u' ||
        ascii_lower(value[2U]) != 'd' || ascii_lower(value[3U]) != 'i' ||
        ascii_lower(value[4U]) != 'o' || value[5U] != '/' ||
        value.find('/') != 5U || value.find('/', 6U) != std::string_view::npos) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char byte) {
        return (byte >= 'a' && byte <= 'z') || (byte >= 'A' && byte <= 'Z') ||
               (byte >= '0' && byte <= '9') || byte == '/' || byte == '!' || byte == '#' ||
               byte == '$' || byte == '&' || byte == '^' || byte == '_' || byte == '.' ||
               byte == '+' || byte == '-';
    });
}

[[nodiscard]] bool valid_language(std::string_view value) noexcept {
    if (value == "auto") {
        return true;
    }
    if (value.empty() || value.size() > kMaximumLanguageBytes || value.front() == '-' || value.back() == '-') {
        return false;
    }
    std::size_t subtag_length = 0U;
    std::size_t subtag_index = 0U;
    for (const char byte : value) {
        if (byte == '-') {
            if ((subtag_index == 0U && (subtag_length < 2U || subtag_length > 8U)) ||
                (subtag_index != 0U && (subtag_length == 0U || subtag_length > 8U))) {
                return false;
            }
            ++subtag_index;
            subtag_length = 0U;
        } else if (ascii_alphanumeric(byte)) {
            ++subtag_length;
        } else {
            return false;
        }
    }
    return (subtag_index == 0U && subtag_length >= 2U && subtag_length <= 8U) ||
           (subtag_index != 0U && subtag_length != 0U && subtag_length <= 8U);
}

[[nodiscard]] bool valid_speaker_id(std::string_view value) noexcept {
    if (value.empty() || value.size() > kMaximumSpeakerIdBytes) {
        return false;
    }
    return std::all_of(value.begin(), value.end(), [](char byte) {
        return ascii_alphanumeric(byte) || byte == '_' || byte == '-' || byte == '.';
    });
}

[[nodiscard]] bool valid_output_format(AudioTranscriptionOutputFormat format) noexcept {
    switch (format) {
    case AudioTranscriptionOutputFormat::plain_text:
    case AudioTranscriptionOutputFormat::srt:
    case AudioTranscriptionOutputFormat::webvtt:
    case AudioTranscriptionOutputFormat::searchable_json:
        return true;
    }
    return false;
}

[[nodiscard]] OperationResult<bool> validate_options(const AudioTranscriberOptions& options,
                                                     std::size_t input_bytes) {
    if (!valid_media_type(options.media_type)) {
        return error(OperationErrorCode::invalid_input, "The selected input must use a valid audio media type.");
    }
    if (!valid_language(options.language)) {
        return error(OperationErrorCode::invalid_input, "Language must be auto or a valid BCP 47 style language tag.");
    }
    if (!valid_output_format(options.output_format)) {
        return error(OperationErrorCode::invalid_input, "The requested transcript output format is not supported.");
    }
    if (options.maximum_input_bytes == 0U ||
        options.maximum_input_bytes > kAudioTranscriberHardMaximumInputBytes ||
        input_bytes == 0U || input_bytes > options.maximum_input_bytes) {
        return error(OperationErrorCode::invalid_input, "Audio input is empty or exceeds the configured size limit.");
    }
    if (options.maximum_output_bytes == 0U ||
        options.maximum_output_bytes > kAudioTranscriberHardMaximumOutputBytes ||
        options.maximum_text_bytes == 0U ||
        options.maximum_text_bytes > kAudioTranscriberHardMaximumTextBytes) {
        return error(OperationErrorCode::invalid_input, "Transcript output and text limits are outside supported bounds.");
    }
    if (options.maximum_segments == 0U || options.maximum_segments > kAudioTranscriberHardMaximumSegments ||
        options.maximum_intervals == 0U || options.maximum_intervals > kAudioTranscriberHardMaximumIntervals ||
        options.maximum_speakers == 0U || options.maximum_speakers > kAudioTranscriberHardMaximumSpeakers) {
        return error(OperationErrorCode::invalid_input, "Transcript resource limits are outside supported bounds.");
    }
    if (options.duration_ms.has_value() &&
        (*options.duration_ms == 0U || *options.duration_ms > kAudioTranscriberHardMaximumDurationMs)) {
        return error(OperationErrorCode::invalid_input, "Audio duration must be between 1 millisecond and 7 days.");
    }
    if (options.consented_external_provider_id.has_value() &&
        !valid_identifier(*options.consented_external_provider_id, 64U)) {
        return error(OperationErrorCode::invalid_input, "The external-provider consent identifier is invalid.");
    }
    return true;
}

[[nodiscard]] OperationResult<bool>
validate_disclosure(const AudioTranscriptionProviderDisclosure& disclosure) {
    if (!valid_identifier(disclosure.provider_id, 64U) ||
        !valid_display_text(disclosure.display_name, 128U) || disclosure.display_name.empty() ||
        !valid_display_text(disclosure.service_name, kMaximumDisclosureFieldBytes) ||
        disclosure.service_name.empty() || !valid_display_text(disclosure.model_name, kMaximumDisclosureFieldBytes) ||
        disclosure.model_name.empty() ||
        !valid_display_text(disclosure.processing_location, kMaximumDisclosureFieldBytes) ||
        disclosure.processing_location.empty() ||
        !valid_display_text(disclosure.retention_statement, kMaximumDisclosureFieldBytes) ||
        disclosure.retention_statement.empty()) {
        return error(OperationErrorCode::unsupported,
                     "The configured transcription provider has incomplete or invalid disclosure metadata.");
    }
    switch (disclosure.kind) {
    case AudioTranscriptionProviderKind::local:
        if (disclosure.network_access) {
            return error(OperationErrorCode::unsupported,
                         "The configured local transcription provider reports network access and was rejected.");
        }
        break;
    case AudioTranscriptionProviderKind::external:
        if (!disclosure.network_access) {
            return error(OperationErrorCode::unsupported,
                         "The configured external transcription provider has inconsistent network disclosure.");
        }
        break;
    default:
        return error(OperationErrorCode::unsupported, "The configured transcription provider kind is unsupported.");
    }
    if (disclosure.supported_media_types.empty() ||
        disclosure.supported_media_types.size() > kMaximumProviderMediaTypes) {
        return error(OperationErrorCode::unsupported,
                     "The configured transcription provider has no bounded audio-format declaration.");
    }
    std::set<std::string> media_types;
    for (const auto& media_type : disclosure.supported_media_types) {
        if (!valid_media_type(media_type) || !media_types.insert(lower_ascii(media_type)).second) {
            return error(OperationErrorCode::unsupported,
                         "The configured transcription provider has an invalid audio-format declaration.");
        }
    }
    return true;
}

[[nodiscard]] OperationError sanitized_provider_error(OperationErrorCode code) {
    switch (code) {
    case OperationErrorCode::cancelled:
        return error(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
    case OperationErrorCode::invalid_input:
        return error(OperationErrorCode::invalid_input, "The configured provider could not process the selected audio.");
    case OperationErrorCode::not_found:
        return error(OperationErrorCode::not_found, "The configured transcription provider is unavailable.");
    case OperationErrorCode::permission_denied:
        return error(OperationErrorCode::permission_denied, "The configured transcription provider denied the request.");
    case OperationErrorCode::io_error:
        return error(OperationErrorCode::io_error, "The transcription provider could not complete its operation.");
    case OperationErrorCode::unsupported:
        return error(OperationErrorCode::unsupported, "The configured provider does not support this transcription request.");
    case OperationErrorCode::internal_error:
        return error(OperationErrorCode::internal_error, "The transcription provider failed without a safe diagnostic.");
    }
    return error(OperationErrorCode::internal_error, "The transcription provider failed without a safe diagnostic.");
}

[[nodiscard]] bool is_cancelled(std::stop_token cancellation) noexcept {
    return cancellation.stop_requested();
}

[[nodiscard]] bool contains_non_whitespace(std::string_view value) noexcept {
    return std::any_of(value.begin(), value.end(), [](unsigned char byte) {
        return byte != ' ' && byte != '\t' && byte != '\r' && byte != '\n';
    });
}

[[nodiscard]] OperationResult<bool>
validate_response(AudioTranscriptionProviderResponse& response, const AudioTranscriberOptions& options,
                  const AudioTranscriptionProviderDisclosure& disclosure, std::size_t& text_bytes,
                  bool& speakers_available, std::stop_token cancellation) {
    if (response.segments.size() > options.maximum_segments ||
        response.processed_intervals.size() > options.maximum_intervals) {
        return error(OperationErrorCode::unsupported, "The provider result exceeds the configured segment or coverage limits.");
    }
    if (response.detected_language.has_value() &&
        (*response.detected_language == "auto" || !valid_language(*response.detected_language))) {
        return error(OperationErrorCode::unsupported, "The provider returned invalid language metadata.");
    }
    std::size_t total_text_bytes = 0U;
    std::set<std::string> speakers;
    for (const auto& segment : response.segments) {
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Audio transcription was cancelled while validating segments.");
        }
        if (segment.start_ms >= segment.end_ms || segment.end_ms > kAudioTranscriberHardMaximumDurationMs ||
            (options.duration_ms.has_value() && segment.end_ms > *options.duration_ms)) {
            return error(OperationErrorCode::unsupported, "The provider returned an invalid transcript timestamp range.");
        }
        if (!valid_display_text(segment.text, options.maximum_text_bytes, true) ||
            !contains_non_whitespace(segment.text)) {
            return error(OperationErrorCode::unsupported, "The provider returned invalid or empty transcript text.");
        }
        if (segment.text.size() > options.maximum_text_bytes - total_text_bytes) {
            return error(OperationErrorCode::unsupported, "The provider transcript exceeds the configured text-size limit.");
        }
        total_text_bytes += segment.text.size();
        if (segment.speaker_id.has_value()) {
            if (!disclosure.supports_speaker_separation || !valid_speaker_id(*segment.speaker_id)) {
                return error(OperationErrorCode::unsupported, "The provider returned undeclared or invalid speaker metadata.");
            }
            speakers.insert(*segment.speaker_id);
            if (speakers.size() > options.maximum_speakers) {
                return error(OperationErrorCode::unsupported, "The provider transcript exceeds the configured speaker limit.");
            }
        }
    }
    std::stable_sort(response.segments.begin(), response.segments.end(), [](const auto& left, const auto& right) {
        if (left.start_ms != right.start_ms) {
            return left.start_ms < right.start_ms;
        }
        return left.end_ms < right.end_ms;
    });
    if (is_cancelled(cancellation)) {
        return error(OperationErrorCode::cancelled, "Audio transcription was cancelled while ordering segments.");
    }

    std::uint64_t previous_end = 0U;
    bool have_previous = false;
    for (const auto& interval : response.processed_intervals) {
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Audio transcription was cancelled while validating coverage.");
        }
        if (interval.start_ms >= interval.end_ms || interval.end_ms > kAudioTranscriberHardMaximumDurationMs ||
            (options.duration_ms.has_value() && interval.end_ms > *options.duration_ms) ||
            (have_previous && interval.start_ms < previous_end)) {
            return error(OperationErrorCode::unsupported, "The provider returned invalid audio-coverage intervals.");
        }
        previous_end = interval.end_ms;
        have_previous = true;
    }
    text_bytes = total_text_bytes;
    speakers_available = !speakers.empty();
    return true;
}

[[nodiscard]] std::vector<AudioTranscriptionInterval>
merge_intervals(const std::vector<AudioTranscriptionInterval>& intervals,
                std::stop_token cancellation, bool& cancelled) {
    std::vector<AudioTranscriptionInterval> merged;
    merged.reserve(intervals.size());
    for (const auto& interval : intervals) {
        if (is_cancelled(cancellation)) {
            cancelled = true;
            return {};
        }
        if (merged.empty() || interval.start_ms > merged.back().end_ms) {
            merged.push_back(interval);
        } else if (interval.end_ms > merged.back().end_ms) {
            merged.back().end_ms = interval.end_ms;
        }
    }
    return merged;
}

[[nodiscard]] AudioTranscriptionCoverage make_coverage(const AudioTranscriptionProviderResponse& response,
                                                       const AudioTranscriberOptions& options,
                                                       std::stop_token cancellation,
                                                       bool& cancelled) {
    AudioTranscriptionCoverage coverage;
    coverage.duration_ms = options.duration_ms;
    coverage.provider_reported_complete = response.transcription_complete;
    coverage.partial = !response.transcription_complete;

    std::vector<AudioTranscriptionInterval> intervals;
    if (!response.processed_intervals.empty()) {
        intervals = response.processed_intervals;
        coverage.known = true;
    } else if (!response.segments.empty()) {
        intervals.reserve(response.segments.size());
        for (const auto& segment : response.segments) {
            if (is_cancelled(cancellation)) {
                cancelled = true;
                return coverage;
            }
            intervals.push_back({segment.start_ms, segment.end_ms});
        }
        coverage.estimated_from_transcript_segments = true;
    } else if (!options.duration_ms.has_value()) {
        return coverage;
    }

    const auto merged = merge_intervals(intervals, cancellation, cancelled);
    if (cancelled) {
        return coverage;
    }
    if (!coverage.duration_ms.has_value() && response.transcription_complete && !merged.empty()) {
        // A complete provider-reported interval set can supply the duration when the caller did
        // not know it in advance (for example, after a local decoder has counted all samples).
        coverage.duration_ms = merged.back().end_ms;
    }
    std::uint64_t covered{};
    for (const auto& interval : merged) {
        if (is_cancelled(cancellation)) {
            cancelled = true;
            return coverage;
        }
        const auto duration = interval.end_ms - interval.start_ms;
        if (duration > std::numeric_limits<std::uint64_t>::max() - covered) {
            cancelled = true; // Signals an impossible overflow to the caller as a failed result.
            return coverage;
        }
        covered += duration;
    }
    coverage.covered_ms = covered;
    if (coverage.duration_ms.has_value()) {
        coverage.uncovered_ms = *coverage.duration_ms - std::min(*coverage.duration_ms, covered);
        coverage.covered_fraction = static_cast<double>(covered) / static_cast<double>(*coverage.duration_ms);
        if (!coverage.estimated_from_transcript_segments && covered < *coverage.duration_ms) {
            coverage.partial = true;
        }
    }
    return coverage;
}

class BoundedOutput {
  public:
    explicit BoundedOutput(std::size_t maximum) : maximum_(maximum) {}

    [[nodiscard]] bool append(std::string_view value) {
        if (value.size() > maximum_ - value_.size()) {
            return false;
        }
        value_.append(value);
        return true;
    }

    [[nodiscard]] bool append(char value) {
        if (value_.size() == maximum_) {
            return false;
        }
        value_.push_back(value);
        return true;
    }

    [[nodiscard]] bool append_number(std::uint64_t number) {
        std::array<char, 32U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), number);
        if (converted.ec != std::errc{}) {
            return false;
        }
        return append(std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())));
    }

    [[nodiscard]] bool append_json_string(std::string_view value) {
        if (!append('"')) {
            return false;
        }
        constexpr char digits[] = "0123456789abcdef";
        for (const unsigned char byte : value) {
            switch (byte) {
            case '"':
                if (!append("\\\"")) return false;
                break;
            case '\\':
                if (!append("\\\\")) return false;
                break;
            case '\b':
                if (!append("\\b")) return false;
                break;
            case '\f':
                if (!append("\\f")) return false;
                break;
            case '\n':
                if (!append("\\n")) return false;
                break;
            case '\r':
                if (!append("\\r")) return false;
                break;
            case '\t':
                if (!append("\\t")) return false;
                break;
            default:
                if (byte < 0x20U) {
                    const char escaped[] = {'\\', 'u', '0', '0', digits[(byte >> 4U) & 0x0fU],
                                            digits[byte & 0x0fU]};
                    if (!append(std::string_view(escaped, sizeof(escaped)))) return false;
                } else if (!append(static_cast<char>(byte))) {
                    return false;
                }
                break;
            }
        }
        return append('"');
    }

    [[nodiscard]] bool append_json_optional_string(const std::optional<std::string>& value) {
        return value.has_value() ? append_json_string(*value) : append("null");
    }

    [[nodiscard]] bool append_time(std::uint64_t milliseconds, char fraction_separator) {
        const std::uint64_t hours = milliseconds / 3'600'000ULL;
        const std::uint64_t minutes = (milliseconds / 60'000ULL) % 60ULL;
        const std::uint64_t seconds = (milliseconds / 1'000ULL) % 60ULL;
        const std::uint64_t millis = milliseconds % 1'000ULL;
        if (!append_padded(hours, 2U) || !append(':') || !append_padded(minutes, 2U) || !append(':') ||
            !append_padded(seconds, 2U) || !append(fraction_separator) || !append_padded(millis, 3U)) {
            return false;
        }
        return true;
    }

    [[nodiscard]] bool append_subtitle_text(std::string_view value) {
        for (std::size_t index = 0U; index < value.size(); ++index) {
            const char byte = value[index];
            if (byte == '&') {
                if (!append("&amp;")) return false;
            } else if (byte == '<') {
                if (!append("&lt;")) return false;
            } else if (byte == '>') {
                if (!append("&gt;")) return false;
            } else if (byte == '\r') {
                if (index + 1U < value.size() && value[index + 1U] == '\n') ++index;
                if (!append("\r\n")) return false;
            } else if (byte == '\n') {
                if (!append("\r\n")) return false;
            } else if (!append(byte)) {
                return false;
            }
        }
        return true;
    }

    [[nodiscard]] std::string take() && { return std::move(value_); }
  private:
    [[nodiscard]] bool append_padded(std::uint64_t value, std::size_t minimum_width) {
        std::array<char, 32U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(), value);
        if (converted.ec != std::errc{}) {
            return false;
        }
        const auto width = static_cast<std::size_t>(converted.ptr - buffer.data());
        for (std::size_t index = width; index < minimum_width; ++index) {
            if (!append('0')) return false;
        }
        return append(std::string_view(buffer.data(), width));
    }

    std::size_t maximum_;
    std::string value_;
};

[[nodiscard]] bool append_coverage_json(BoundedOutput& output, const AudioTranscriptionCoverage& coverage) {
    if (!output.append("{\"duration_ms\":")) return false;
    if (coverage.duration_ms.has_value()) {
        if (!output.append_number(*coverage.duration_ms)) return false;
    } else if (!output.append("null")) {
        return false;
    }
    if (!output.append(",\"covered_ms\":")) return false;
    if (coverage.covered_ms.has_value()) {
        if (!output.append_number(*coverage.covered_ms)) return false;
    } else if (!output.append("null")) {
        return false;
    }
    if (!output.append(",\"uncovered_ms\":")) return false;
    if (coverage.uncovered_ms.has_value()) {
        if (!output.append_number(*coverage.uncovered_ms)) return false;
    } else if (!output.append("null")) {
        return false;
    }
    if (!output.append(",\"covered_fraction\":")) return false;
    if (coverage.covered_fraction.has_value()) {
        std::array<char, 64U> buffer{};
        const auto converted = std::to_chars(buffer.data(), buffer.data() + buffer.size(),
                                             *coverage.covered_fraction, std::chars_format::general, 12);
        if (converted.ec != std::errc{} ||
            !output.append(std::string_view(buffer.data(), static_cast<std::size_t>(converted.ptr - buffer.data())))) {
            return false;
        }
    } else if (!output.append("null")) {
        return false;
    }
    return output.append(",\"known\":") && output.append(coverage.known ? "true" : "false") &&
           output.append(",\"estimated_from_transcript_segments\":") &&
           output.append(coverage.estimated_from_transcript_segments ? "true" : "false") &&
           output.append(",\"provider_reported_complete\":") &&
           output.append(coverage.provider_reported_complete ? "true" : "false") &&
           output.append(",\"partial\":") && output.append(coverage.partial ? "true" : "false") &&
           output.append('}');
}

[[nodiscard]] OperationResult<std::string>
render_impl(const AudioTranscriptionReport& report, AudioTranscriptionOutputFormat format,
            std::size_t maximum_output_bytes, std::stop_token cancellation) {
    if (!valid_output_format(format)) {
        return error(OperationErrorCode::invalid_input, "The requested transcript output format is not supported.");
    }
    if (maximum_output_bytes == 0U || maximum_output_bytes > kAudioTranscriberHardMaximumOutputBytes) {
        return error(OperationErrorCode::invalid_input, "Transcript output limit is outside supported bounds.");
    }
    const auto disclosure_result = validate_disclosure(report.provider);
    if (std::holds_alternative<OperationError>(disclosure_result) ||
        report.segments.size() > kAudioTranscriberHardMaximumSegments ||
        report.input_bytes == 0U || report.input_bytes > kAudioTranscriberHardMaximumInputBytes ||
        report.transcript_text_bytes > kAudioTranscriberHardMaximumTextBytes ||
        !valid_language(report.requested_language) ||
        (report.detected_language.has_value() &&
         (*report.detected_language == "auto" || !valid_language(*report.detected_language))) ||
        !valid_media_type(report.media_type) || !valid_output_format(report.output_format)) {
        return error(OperationErrorCode::invalid_input, "The transcript report is outside supported bounds.");
    }
    const auto& coverage = report.coverage;
    if ((coverage.duration_ms.has_value() &&
         (*coverage.duration_ms == 0U || *coverage.duration_ms > kAudioTranscriberHardMaximumDurationMs)) ||
        (coverage.covered_ms.has_value() && *coverage.covered_ms > kAudioTranscriberHardMaximumDurationMs) ||
        (coverage.uncovered_ms.has_value() && *coverage.uncovered_ms > kAudioTranscriberHardMaximumDurationMs) ||
        (coverage.covered_fraction.has_value() &&
         (!std::isfinite(*coverage.covered_fraction) || *coverage.covered_fraction < 0.0 ||
          *coverage.covered_fraction > 1.0)) ||
        (coverage.duration_ms.has_value() && coverage.covered_ms.has_value() &&
         *coverage.covered_ms > *coverage.duration_ms) ||
        (coverage.duration_ms.has_value() && coverage.uncovered_ms.has_value() &&
         *coverage.uncovered_ms > *coverage.duration_ms) ||
        (!coverage.duration_ms.has_value() && coverage.covered_fraction.has_value())) {
        return error(OperationErrorCode::invalid_input, "The transcript report has invalid coverage metadata.");
    }
    std::size_t observed_text_bytes = 0U;
    for (const auto& segment : report.segments) {
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Transcript rendering was cancelled.");
        }
        if (segment.start_ms >= segment.end_ms || segment.end_ms > kAudioTranscriberHardMaximumDurationMs ||
            (coverage.duration_ms.has_value() && segment.end_ms > *coverage.duration_ms) ||
            !valid_display_text(segment.text, kAudioTranscriberHardMaximumTextBytes, true) ||
            !contains_non_whitespace(segment.text) || segment.text.size() >
                kAudioTranscriberHardMaximumTextBytes - observed_text_bytes ||
            (segment.speaker_id.has_value() &&
             (!report.provider.supports_speaker_separation || !valid_speaker_id(*segment.speaker_id)))) {
            return error(OperationErrorCode::invalid_input, "The transcript report contains an invalid segment.");
        }
        observed_text_bytes += segment.text.size();
    }
    if (observed_text_bytes != report.transcript_text_bytes) {
        return error(OperationErrorCode::invalid_input, "The transcript report text-size metadata is inconsistent.");
    }
    BoundedOutput output(maximum_output_bytes);
    const auto append_speaker_prefix = [&output](const AudioTranscriptionSegment& segment, bool escaped) {
        if (!segment.speaker_id.has_value()) return true;
        return escaped ? output.append('[') && output.append_subtitle_text(*segment.speaker_id) &&
                             output.append("]: ")
                       : output.append('[') && output.append(*segment.speaker_id) && output.append("]: ");
    };

    switch (format) {
    case AudioTranscriptionOutputFormat::plain_text:
        for (const auto& segment : report.segments) {
            if (is_cancelled(cancellation)) {
                return error(OperationErrorCode::cancelled, "Transcript rendering was cancelled.");
            }
            if (!append_speaker_prefix(segment, false) || !output.append(segment.text) || !output.append('\n')) {
                return error(OperationErrorCode::invalid_input, "Transcript output exceeds the configured size limit.");
            }
        }
        break;
    case AudioTranscriptionOutputFormat::srt:
    case AudioTranscriptionOutputFormat::webvtt: {
        const bool webvtt = format == AudioTranscriptionOutputFormat::webvtt;
        if (webvtt && !output.append("WEBVTT\r\n\r\n")) {
            return error(OperationErrorCode::invalid_input, "Transcript output exceeds the configured size limit.");
        }
        for (std::size_t index = 0U; index < report.segments.size(); ++index) {
            if (is_cancelled(cancellation)) {
                return error(OperationErrorCode::cancelled, "Transcript rendering was cancelled.");
            }
            const auto& segment = report.segments[index];
            if ((!webvtt && (!output.append_number(index + 1U) || !output.append("\r\n"))) ||
                !output.append_time(segment.start_ms, webvtt ? '.' : ',') || !output.append(" --> ") ||
                !output.append_time(segment.end_ms, webvtt ? '.' : ',') || !output.append("\r\n") ||
                !append_speaker_prefix(segment, true) || !output.append_subtitle_text(segment.text) ||
                !output.append("\r\n\r\n")) {
                return error(OperationErrorCode::invalid_input, "Transcript output exceeds the configured size limit.");
            }
        }
        break;
    }
    case AudioTranscriptionOutputFormat::searchable_json: {
        if (!output.append("{\"schema_version\":1,\"searchable\":true,\"search_semantics\":\"utf8_substring_ascii_case_insensitive\",\"provider\":{\"provider_id\":" ) ||
            !output.append_json_string(report.provider.provider_id) || !output.append(",\"display_name\":") ||
            !output.append_json_string(report.provider.display_name) || !output.append(",\"kind\":") ||
            !output.append_json_string(to_string(report.provider.kind)) || !output.append(",\"service_name\":") ||
            !output.append_json_string(report.provider.service_name) || !output.append(",\"model_name\":") ||
            !output.append_json_string(report.provider.model_name) || !output.append(",\"processing_location\":") ||
            !output.append_json_string(report.provider.processing_location) || !output.append(",\"retention_statement\":") ||
            !output.append_json_string(report.provider.retention_statement) || !output.append(",\"network_access\":") ||
            !output.append(report.provider.network_access ? "true" : "false") ||
            !output.append(",\"supports_language_selection\":") ||
            !output.append(report.provider.supports_language_selection ? "true" : "false") ||
            !output.append(",\"supports_speaker_separation\":") ||
            !output.append(report.provider.supports_speaker_separation ? "true" : "false") ||
            !output.append("},\"media_type\":") || !output.append_json_string(report.media_type) ||
            !output.append(",\"requested_language\":") || !output.append_json_string(report.requested_language) ||
            !output.append(",\"detected_language\":") || !output.append_json_optional_string(report.detected_language) ||
            !output.append(",\"speaker_separation_requested\":") ||
            !output.append(report.speaker_separation_requested ? "true" : "false") ||
            !output.append(",\"speaker_ids_available\":") ||
            !output.append(report.speaker_ids_available ? "true" : "false") ||
            !output.append(",\"coverage\":") || !append_coverage_json(output, report.coverage) ||
            !output.append(",\"segments\":[")) {
            return error(OperationErrorCode::invalid_input, "Transcript output exceeds the configured size limit.");
        }
        for (std::size_t index = 0U; index < report.segments.size(); ++index) {
            if (is_cancelled(cancellation)) {
                return error(OperationErrorCode::cancelled, "Transcript rendering was cancelled.");
            }
            const auto& segment = report.segments[index];
            if ((index != 0U && !output.append(',')) || !output.append("{\"start_ms\":") ||
                !output.append_number(segment.start_ms) || !output.append(",\"end_ms\":") ||
                !output.append_number(segment.end_ms) || !output.append(",\"speaker_id\":") ||
                !output.append_json_optional_string(segment.speaker_id) || !output.append(",\"text\":") ||
                !output.append_json_string(segment.text) || !output.append('}')) {
                return error(OperationErrorCode::invalid_input, "Transcript output exceeds the configured size limit.");
            }
        }
        if (!output.append("]}")) {
            return error(OperationErrorCode::invalid_input, "Transcript output exceeds the configured size limit.");
        }
        break;
    }
    }
    return std::move(output).take();
}

} // namespace

OperationResult<AudioTranscriptionReport>
transcribe_audio(std::string_view audio_bytes, AudioTranscriptionProvider* provider,
                 const AudioTranscriberOptions& options, std::stop_token cancellation) {
    try {
        const auto options_result = validate_options(options, audio_bytes.size());
        if (std::holds_alternative<OperationError>(options_result)) {
            return std::get<OperationError>(options_result);
        }
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Audio transcription was cancelled before provider selection.");
        }
        if (provider == nullptr) {
            return error(OperationErrorCode::unsupported,
                         "No local recognition engine or explicitly configured provider adapter is available.");
        }

        const auto& disclosure_source = provider->disclosure();
        const auto disclosure_result = validate_disclosure(disclosure_source);
        if (std::holds_alternative<OperationError>(disclosure_result)) {
            return std::get<OperationError>(disclosure_result);
        }
        const AudioTranscriptionProviderDisclosure disclosure = disclosure_source;
        const auto media_type = lower_ascii(options.media_type);
        const bool media_type_supported = std::any_of(
            disclosure.supported_media_types.begin(), disclosure.supported_media_types.end(),
            [&media_type](const auto& supported) { return lower_ascii(supported) == media_type; });
        if (!media_type_supported) {
            return error(OperationErrorCode::unsupported,
                         "The selected provider does not declare support for this audio media type.");
        }
        if (options.language != "auto" && !disclosure.supports_language_selection) {
            return error(OperationErrorCode::unsupported,
                         "The selected provider does not declare language-selection support.");
        }
        if (options.request_speaker_separation && !disclosure.supports_speaker_separation) {
            return error(OperationErrorCode::unsupported,
                         "The selected provider does not declare speaker-separation support.");
        }
        if (disclosure.kind == AudioTranscriptionProviderKind::external &&
            (!options.consented_external_provider_id.has_value() ||
             *options.consented_external_provider_id != disclosure.provider_id)) {
            return error(OperationErrorCode::permission_denied,
                         "External transcription requires explicit consent for the disclosed provider.");
        }
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Audio transcription was cancelled before audio was submitted.");
        }

        const AudioTranscriptionProviderRequest request{
            audio_bytes, media_type, options.language, options.duration_ms, options.maximum_segments,
            options.maximum_text_bytes, options.maximum_intervals, options.maximum_speakers,
            options.request_speaker_separation, options.report_progress};
        OperationResult<AudioTranscriptionProviderResponse> provider_result =
            error(OperationErrorCode::internal_error, "Provider did not return a result.");
        try {
            provider_result = provider->transcribe(request, cancellation);
        } catch (...) {
            return error(OperationErrorCode::internal_error,
                         "The transcription provider failed without a safe diagnostic.");
        }
        if (std::holds_alternative<OperationError>(provider_result)) {
            return sanitized_provider_error(std::get<OperationError>(provider_result).code);
        }
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Audio transcription was cancelled by the caller.");
        }

        auto response = std::get<AudioTranscriptionProviderResponse>(std::move(provider_result));
        std::size_t transcript_text_bytes{};
        bool speaker_ids_available{};
        const auto response_validation = validate_response(response, options, disclosure,
                                                           transcript_text_bytes, speaker_ids_available, cancellation);
        if (std::holds_alternative<OperationError>(response_validation)) {
            return std::get<OperationError>(response_validation);
        }

        bool coverage_cancelled = false;
        auto coverage = make_coverage(response, options, cancellation, coverage_cancelled);
        if (coverage_cancelled) {
            return error(is_cancelled(cancellation) ? OperationErrorCode::cancelled : OperationErrorCode::internal_error,
                         is_cancelled(cancellation) ? "Audio transcription was cancelled while calculating coverage."
                                                    : "The provider coverage result exceeds supported arithmetic bounds.");
        }
        AudioTranscriptionReport report;
        report.provider = disclosure;
        report.requested_language = options.language;
        report.detected_language = std::move(response.detected_language);
        report.media_type = media_type;
        report.output_format = options.output_format;
        report.input_bytes = audio_bytes.size();
        report.transcript_text_bytes = transcript_text_bytes;
        report.speaker_separation_requested = options.request_speaker_separation;
        report.speaker_ids_available = speaker_ids_available;
        report.coverage = coverage;
        report.segments = std::move(response.segments);
        auto rendered = render_impl(report, options.output_format, options.maximum_output_bytes, cancellation);
        if (std::holds_alternative<OperationError>(rendered)) {
            return std::get<OperationError>(rendered);
        }
        report.formatted_output_utf8 = std::get<std::string>(std::move(rendered));
        report.output_bytes = report.formatted_output_utf8.size();
        report.output_available = true;
        return report;
    } catch (...) {
        return error(OperationErrorCode::internal_error, "Audio transcription failed without a safe diagnostic.");
    }
}

OperationResult<std::string> render_audio_transcript(const AudioTranscriptionReport& report,
                                                     AudioTranscriptionOutputFormat format,
                                                     std::size_t maximum_output_bytes,
                                                     std::stop_token cancellation) {
    try {
        if (is_cancelled(cancellation)) {
            return error(OperationErrorCode::cancelled, "Transcript rendering was cancelled.");
        }
        return render_impl(report, format, maximum_output_bytes, cancellation);
    } catch (...) {
        return error(OperationErrorCode::internal_error, "Transcript rendering failed without a safe diagnostic.");
    }
}

OperationResult<std::vector<AudioTranscriptionSearchHit>>
search_audio_transcript(const AudioTranscriptionReport& report, std::string_view query,
                        std::size_t maximum_hits, std::stop_token cancellation) {
    try {
        if (query.empty() || query.size() > kMaximumSearchQueryBytes || !valid_display_text(query, kMaximumSearchQueryBytes) ||
            maximum_hits == 0U || maximum_hits > kMaximumSearchHits) {
            return error(OperationErrorCode::invalid_input, "Search query and hit limit are outside supported bounds.");
        }
        if (report.segments.size() > kAudioTranscriberHardMaximumSegments) {
            return error(OperationErrorCode::invalid_input, "The transcript report exceeds the supported segment limit.");
        }
        std::vector<std::size_t> prefix(query.size());
        for (std::size_t index = 1U, matched = 0U; index < query.size(); ++index) {
            if (is_cancelled(cancellation)) {
                return error(OperationErrorCode::cancelled, "Transcript search was cancelled.");
            }
            while (matched != 0U && ascii_lower(query[index]) != ascii_lower(query[matched])) {
                matched = prefix[matched - 1U];
            }
            if (ascii_lower(query[index]) == ascii_lower(query[matched])) {
                ++matched;
            }
            prefix[index] = matched;
        }
        std::vector<AudioTranscriptionSearchHit> hits;
        hits.reserve(std::min(maximum_hits, report.segments.size()));
        std::size_t scanned_text_bytes = 0U;
        for (std::size_t index = 0U; index < report.segments.size(); ++index) {
            if (is_cancelled(cancellation)) {
                return error(OperationErrorCode::cancelled, "Transcript search was cancelled.");
            }
            const auto& segment = report.segments[index];
            if (segment.start_ms >= segment.end_ms || segment.end_ms > kAudioTranscriberHardMaximumDurationMs ||
                segment.text.size() > kAudioTranscriberHardMaximumTextBytes ||
                segment.text.size() > kAudioTranscriberHardMaximumTextBytes - scanned_text_bytes ||
                !valid_display_text(segment.text, kAudioTranscriberHardMaximumTextBytes, true) ||
                (segment.speaker_id.has_value() && !valid_speaker_id(*segment.speaker_id))) {
                return error(OperationErrorCode::invalid_input, "The transcript report contains invalid text.");
            }
            scanned_text_bytes += segment.text.size();
            if (segment.text.size() < query.size()) {
                continue;
            }
            bool found = false;
            std::size_t matched = 0U;
            for (std::size_t offset = 0U; offset < segment.text.size(); ++offset) {
                if (is_cancelled(cancellation)) {
                    return error(OperationErrorCode::cancelled, "Transcript search was cancelled.");
                }
                while (matched != 0U && ascii_lower(segment.text[offset]) != ascii_lower(query[matched])) {
                    matched = prefix[matched - 1U];
                }
                if (ascii_lower(segment.text[offset]) == ascii_lower(query[matched])) {
                    ++matched;
                }
                if (matched == query.size()) {
                    found = true;
                    break;
                }
            }
            if (found) {
                hits.push_back({index, segment.start_ms, segment.end_ms, segment.speaker_id});
                if (hits.size() == maximum_hits) {
                    break;
                }
            }
        }
        return hits;
    } catch (...) {
        return error(OperationErrorCode::internal_error, "Transcript search failed without a safe diagnostic.");
    }
}

std::string_view to_string(AudioTranscriptionProviderKind kind) noexcept {
    switch (kind) {
    case AudioTranscriptionProviderKind::local: return "local";
    case AudioTranscriptionProviderKind::external: return "external";
    }
    return "unknown";
}

std::string_view to_string(AudioTranscriptionOutputFormat format) noexcept {
    switch (format) {
    case AudioTranscriptionOutputFormat::plain_text: return "plain_text";
    case AudioTranscriptionOutputFormat::srt: return "srt";
    case AudioTranscriptionOutputFormat::webvtt: return "webvtt";
    case AudioTranscriptionOutputFormat::searchable_json: return "searchable_json";
    }
    return "unknown";
}

} // namespace nudglet::diagnostics
