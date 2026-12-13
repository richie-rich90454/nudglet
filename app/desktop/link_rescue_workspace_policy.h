// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/operation/operation_result.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace nudglet::desktop {

inline constexpr std::string_view kLinkRescueNetworkDisclosure =
    "Each request sends the selected URL, including path and query, to its public host. "
    "Redirects can contact additional public hosts. Hosts can log request metadata. "
    "Local/private destinations are blocked; TLS is verified; no cookies or saved credentials are sent. "
    "Invisible and control characters are escaped in the preview.";

[[nodiscard]] inline std::string sanitize_link_rescue_review_text(
    std::string_view input, std::size_t maximum_bytes = 1U << 20U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 23U> hidden{{
        {"\xD8\x9C", "\\u061C"}, {"\xE2\x80\x8B", "\\u200B"},
        {"\xE2\x80\x8C", "\\u200C"}, {"\xE2\x80\x8D", "\\u200D"},
        {"\xE2\x80\x8E", "\\u200E"}, {"\xE2\x80\x8F", "\\u200F"},
        {"\xE2\x80\xAA", "\\u202A"}, {"\xE2\x80\xAB", "\\u202B"},
        {"\xE2\x80\xAC", "\\u202C"}, {"\xE2\x80\xAD", "\\u202D"},
        {"\xE2\x80\xAE", "\\u202E"}, {"\xE2\x80\xA8", "\\u2028"},
        {"\xE2\x80\xA9", "\\u2029"}, {"\xE2\x81\xA6", "\\u2066"},
        {"\xE2\x81\xA7", "\\u2067"}, {"\xE2\x81\xA8", "\\u2068"},
        {"\xE2\x81\xA9", "\\u2069"}, {"\xE2\x81\xAA", "\\u206A"},
        {"\xE2\x81\xAB", "\\u206B"}, {"\xE2\x81\xAC", "\\u206C"},
        {"\xE2\x81\xAD", "\\u206D"}, {"\xE2\x81\xAE", "\\u206E"},
        {"\xE2\x81\xAF", "\\u206F"},
    }};

    std::string output;
    output.reserve(std::min(input.size(), maximum_bytes));
    std::size_t offset = 0U;
    while (offset < input.size()) {
        std::string_view replacement;
        std::size_t consumed = 1U;
        for (const auto& [sequence, escaped] : hidden) {
            if (input.size() - offset >= sequence.size() &&
                input.substr(offset, sequence.size()) == sequence) {
                replacement = escaped;
                consumed = sequence.size();
                break;
            }
        }
        if (replacement.empty()) {
            const auto byte = static_cast<unsigned char>(input[offset]);
            if (byte < 0x20U || byte == 0x7fU) {
                replacement = " ";
            } else if (input[offset] == '@') {
                replacement = "\\x40";
            } else {
                const std::size_t utf8_bytes = byte < 0x80U ? 1U
                    : (byte & 0xe0U) == 0xc0U ? 2U
                    : (byte & 0xf0U) == 0xe0U ? 3U
                    : (byte & 0xf8U) == 0xf0U ? 4U : 1U;
                consumed = std::min(utf8_bytes, input.size() - offset);
                replacement = input.substr(offset, consumed);
            }
        }
        if (replacement.size() > maximum_bytes - std::min(maximum_bytes, output.size())) break;
        output.append(replacement);
        offset += consumed;
    }
    if (offset < input.size() && maximum_bytes > 0U) {
        constexpr std::string_view ellipsis = "...";
        if (output.size() + ellipsis.size() > maximum_bytes) {
            output.resize(maximum_bytes > ellipsis.size() ? maximum_bytes - ellipsis.size() : 0U);
        }
        output.append(ellipsis.substr(0U, maximum_bytes - output.size()));
    }
    return output;
}

[[nodiscard]] inline std::string format_link_rescue_review_targets(
    const std::vector<std::string>& targets, std::size_t maximum_bytes = 1U << 20U) {
    std::string joined;
    for (const auto& target : targets) {
        if (!joined.empty()) joined.push_back('\n');
        if (target.size() > maximum_bytes - std::min(maximum_bytes, joined.size())) {
            joined.append(target.substr(0U, maximum_bytes - std::min(maximum_bytes, joined.size())));
            return sanitize_link_rescue_review_text(joined, maximum_bytes);
        }
        joined.append(target);
    }
    return sanitize_link_rescue_review_text(joined, maximum_bytes);
}

// Keeps the exact offline-prepared targets bound to the input the user reviewed.
// Consent is consumed when a request starts, so retrying always requires a new check.
class LinkRescueResolutionReview final {
public:
    void prepare(std::string source, std::vector<std::string> normalized_targets) {
        if (source.empty() || normalized_targets.empty()) {
            invalidate();
            return;
        }
        source_ = std::move(source);
        targets_ = std::move(normalized_targets);
        consented_ = false;
    }

    void invalidate() noexcept {
        source_.clear();
        targets_.clear();
        consented_ = false;
    }

    [[nodiscard]] bool matches(std::string_view current_source) const noexcept {
        return !targets_.empty() && current_source == source_;
    }

    [[nodiscard]] bool set_consent(std::string_view current_source, bool accepted) noexcept {
        if (!matches(current_source)) {
            consented_ = false;
            return false;
        }
        consented_ = accepted;
        return true;
    }

    [[nodiscard]] bool consented_for(std::string_view current_source) const noexcept {
        return matches(current_source) && consented_;
    }

    [[nodiscard]] std::optional<std::vector<std::string>> authorize_and_consume(
        std::string_view current_source) {
        if (!consented_for(current_source)) {
            if (!matches(current_source)) consented_ = false;
            return std::nullopt;
        }
        consented_ = false;
        return targets_;
    }

    [[nodiscard]] const std::vector<std::string>& targets() const noexcept { return targets_; }

private:
    std::string source_;
    std::vector<std::string> targets_;
    bool consented_{};
};

struct LinkRescueFailurePresentation {
    bool clear_report{true};
    bool partial_result_available{};
    std::string_view cancellation_message;
};

[[nodiscard]] inline LinkRescueFailurePresentation link_rescue_failure_presentation(
    nudglet::OperationErrorCode code, bool background_operation) noexcept {
    if (code != nudglet::OperationErrorCode::cancelled) return {};
    return LinkRescueFailurePresentation{
        .clear_report = true,
        .partial_result_available = false,
        .cancellation_message = background_operation
            ? "Operation cancelled. No complete result is available."
            : "Operation cancelled.",
    };
}

} // namespace nudglet::desktop
