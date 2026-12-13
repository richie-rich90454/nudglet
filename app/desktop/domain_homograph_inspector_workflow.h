// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include "nudglet/diagnostics/domain_homograph_inspector.h"

#include <algorithm>
#include <array>
#include <exception>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace nudglet::desktop {

// Make controls and Unicode formatting characters visible before placing untrusted domain text
// into native widgets. The analyzer validates UTF-8 before a report is available; ordinary UTF-8
// bytes are retained unchanged for readable IDN review.
[[nodiscard]] inline std::string safe_domain_review_display(std::string_view input,
                                                             std::size_t limit = 3'000U) {
    static constexpr std::array<std::pair<std::string_view, std::string_view>, 14U> hidden{{
        {"\xE2\x80\x8B", "\\u200B"}, {"\xE2\x80\x8C", "\\u200C"},
        {"\xE2\x80\x8D", "\\u200D"}, {"\xE2\x80\x8E", "\\u200E"},
        {"\xE2\x80\x8F", "\\u200F"}, {"\xE2\x80\xAA", "\\u202A"},
        {"\xE2\x80\xAB", "\\u202B"}, {"\xE2\x80\xAC", "\\u202C"},
        {"\xE2\x80\xAD", "\\u202D"}, {"\xE2\x80\xAE", "\\u202E"},
        {"\xE2\x81\xA6", "\\u2066"}, {"\xE2\x81\xA7", "\\u2067"},
        {"\xE2\x81\xA8", "\\u2068"}, {"\xE2\x81\xA9", "\\u2069"},
    }};
    std::string output;
    output.reserve(std::min(input.size(), limit));
    std::size_t offset = 0U;
    const auto append_if_fits = [&output, limit](std::string_view piece) {
        if (piece.size() > limit - std::min(output.size(), limit)) return false;
        output.append(piece);
        return true;
    };
    static constexpr char hex[] = "0123456789ABCDEF";
    for (; offset < input.size() && output.size() < limit;) {
        bool escaped = false;
        for (const auto& [sequence, replacement] : hidden) {
            if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                if (!append_if_fits(replacement)) break;
                offset += sequence.size(); escaped = true; break;
            }
        }
        if (offset < input.size() && !escaped) {
            bool hidden_match = false;
            for (const auto& [sequence, replacement] : hidden) {
                (void)replacement;
                if (input.size() - offset >= sequence.size() && input.substr(offset, sequence.size()) == sequence) {
                    hidden_match = true; break;
                }
            }
            if (hidden_match) break;
        }
        if (escaped) continue;
        const auto byte = static_cast<unsigned char>(input[offset]);
        if (byte < 0x20U || byte == 0x7fU) {
            if (!append_if_fits(" ")) break;
            ++offset;
        } else if (input[offset] == '@') {
            if (!append_if_fits("\\x40")) break;
            ++offset;
        } else if (byte < 0x80U) {
            if (!append_if_fits(input.substr(offset, 1U))) break;
            ++offset;
        } else {
            std::size_t length = byte >= 0xC2U && byte <= 0xDFU ? 2U :
                byte >= 0xE0U && byte <= 0xEFU ? 3U :
                byte >= 0xF0U && byte <= 0xF4U ? 4U : 0U;
            bool valid = length != 0U && input.size() - offset >= length;
            for (std::size_t index = 1U; valid && index < length; ++index) {
                const auto continuation = static_cast<unsigned char>(input[offset + index]);
                valid = continuation >= 0x80U && continuation <= 0xBFU;
            }
            if (valid && length == 3U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                if ((byte == 0xE0U && second < 0xA0U) || (byte == 0xEDU && second >= 0xA0U)) valid = false;
            }
            if (valid && length == 4U) {
                const auto second = static_cast<unsigned char>(input[offset + 1U]);
                if ((byte == 0xF0U && second < 0x90U) || (byte == 0xF4U && second > 0x8FU)) valid = false;
            }
            if (valid) {
                if (!append_if_fits(input.substr(offset, length))) break;
                offset += length;
            } else {
                const char escaped_byte[] = {'\\', 'x', hex[byte >> 4U], hex[byte & 0x0FU]};
                if (!append_if_fits(std::string_view(escaped_byte, sizeof(escaped_byte)))) break;
                ++offset;
            }
        }
    }
    if (offset < input.size()) output.append("...");
    return output;
}

// The native domain review is deliberately local and synchronous. Domains are bounded by the
// analyzer to 4 KiB, and the workflow has no network, filesystem, or export adapter to cancel.
class DomainHomographInspectorWorkflow final {
public:
    using Inspector = std::function<OperationResult<diagnostics::DomainHomographReport>(
        std::string_view, const diagnostics::DomainHomographOptions&)>;

    struct State final {
        std::optional<diagnostics::DomainHomographReport> report;
        std::string message;
    };

    explicit DomainHomographInspectorWorkflow(Inspector inspector = diagnostics::inspect_domain_homograph)
        : inspector_(std::move(inspector)) {}

    [[nodiscard]] const State& inspect(std::string_view domain,
                                       const std::optional<std::string>& comparison = std::nullopt) {
        clear();
        try {
            const auto result = inspector_(domain, diagnostics::DomainHomographOptions{comparison});
            if (const auto* report = std::get_if<diagnostics::DomainHomographReport>(&result)) {
                state_.report = *report;
                state_.message = "Local Unicode pattern review complete. A matching skeleton is a similarity signal, not an ownership or threat verdict.";
            } else {
                state_.message = std::get<OperationError>(result).message;
            }
        } catch (const std::exception&) {
            state_.message = "The local domain review could not be completed.";
        } catch (...) {
            state_.message = "The local domain review could not be completed.";
        }
        return state_;
    }

    void clear() noexcept { state_ = {}; }

    [[nodiscard]] const State& state() const noexcept { return state_; }

    [[nodiscard]] static constexpr std::string_view privacy_disclosure() noexcept {
        return "Analysis runs locally; no network or reputation lookup occurs, and this workspace does not read or write files.";
    }

    [[nodiscard]] static constexpr std::string_view interpretation_disclosure() noexcept {
        return "Findings describe Unicode spelling patterns only; they do not identify ownership, intent, maliciousness, or browser appearance.";
    }

private:
    Inspector inspector_;
    State state_;
};

} // namespace nudglet::desktop
