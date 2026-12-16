// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/local_drop_camera_scanner.h"

#include "nudglet/diagnostics/local_network_drop.h"
#include "nudglet/diagnostics/universal_code_reader.h"

#include <condition_variable>
#include <limits>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

namespace nudglet::diagnostics {
namespace {

void wipe(std::vector<std::uint8_t>& bytes) noexcept {
    volatile std::uint8_t* data = bytes.data();
    for (std::size_t index = 0U; index < bytes.size(); ++index) data[index] = 0U;
}

void wipe(std::string& text) noexcept {
    volatile char* data = text.data();
    for (std::size_t index = 0U; index < text.size(); ++index) data[index] = '\0';
    text.clear();
}

struct DecodedCodesWiper final {
    std::vector<DecodedCode>& codes;
    ~DecodedCodesWiper() {
        for (auto& code : codes) {
            wipe(code.raw_payload);
            wipe(code.text);
            wipe(code.symbology_identifier);
            wipe(code.interpretation.text);
            if (code.interpretation.url) wipe(*code.interpretation.url);
            if (code.interpretation.wifi) {
                wipe(code.interpretation.wifi->ssid);
                wipe(code.interpretation.wifi->authentication);
                if (code.interpretation.wifi->password) wipe(*code.interpretation.wifi->password);
            }
            if (code.interpretation.contact) {
                for (auto& value : code.interpretation.contact->names) wipe(value);
                for (auto& value : code.interpretation.contact->phone_numbers) wipe(value);
                for (auto& value : code.interpretation.contact->email_addresses) wipe(value);
                for (auto& value : code.interpretation.contact->organizations) wipe(value);
            }
        }
    }
};

// ZXing's display name for a symbology has changed between releases ("QRCode" in older
// versions, "QR Code" in current ones). Compare a normalized token so the invitation filter
// depends on the symbology, not on its spelling.
[[nodiscard]] bool is_qr_code_format(std::string_view format) noexcept {
    std::string compact;
    compact.reserve(format.size());
    for (const char value : format) {
        if (value == ' ' || value == '-' || value == '_') continue;
        compact.push_back(value >= 'A' && value <= 'Z' ? static_cast<char>(value - 'A' + 'a') : value);
    }
    return compact == "qrcode";
}

[[nodiscard]] OperationError invalid_frame() {
    return {OperationErrorCode::invalid_input,
            "The camera returned a frame outside the bounded RGB24 scan limits."};
}

[[nodiscard]] OperationError session_timeout() {
    return {OperationErrorCode::not_found,
            "No single readable QR invitation was found before the 15-second camera scan limit."};
}

void wait_until_or_cancel(std::chrono::steady_clock::time_point until,
                          std::stop_token cancellation) {
    std::mutex mutex;
    std::condition_variable_any condition;
    std::unique_lock lock(mutex);
    (void)condition.wait_until(lock, cancellation, until, [] { return false; });
}

} // namespace

LocalDropCameraFrame::~LocalDropCameraFrame() {
    wipe(rgb24);
}

LocalDropCameraFrame::LocalDropCameraFrame(LocalDropCameraFrame&& other) noexcept
    : width(other.width), height(other.height), row_stride(other.row_stride), rgb24(std::move(other.rgb24)) {
    other.width = 0U;
    other.height = 0U;
    other.row_stride = 0U;
}

LocalDropCameraFrame& LocalDropCameraFrame::operator=(LocalDropCameraFrame&& other) noexcept {
    if (this == &other) return *this;
    wipe(rgb24);
    width = other.width;
    height = other.height;
    row_stride = other.row_stride;
    rgb24 = std::move(other.rgb24);
    other.width = 0U;
    other.height = 0U;
    other.row_stride = 0U;
    return *this;
}

OperationResult<std::optional<std::string>>
decode_local_drop_camera_frame(const LocalDropCameraFrame& frame, std::stop_token cancellation) {
    if (cancellation.stop_requested())
        return OperationError{OperationErrorCode::cancelled, "Camera QR scanning was cancelled."};
    if (frame.width == 0U || frame.height == 0U ||
        frame.width > kLocalDropCameraMaximumDimension || frame.height > kLocalDropCameraMaximumDimension ||
        static_cast<std::uint64_t>(frame.width) * frame.height > kLocalDropCameraMaximumPixels ||
        frame.width > std::numeric_limits<std::size_t>::max() / 3U) {
        return invalid_frame();
    }
    const std::size_t minimum_stride = static_cast<std::size_t>(frame.width) * 3U;
    if (frame.row_stride < minimum_stride || frame.row_stride > kLocalDropCameraMaximumFrameBytes ||
        frame.height > std::numeric_limits<std::size_t>::max() / frame.row_stride ||
        frame.rgb24.size() != frame.row_stride * frame.height ||
        frame.rgb24.size() > kLocalDropCameraMaximumFrameBytes) {
        return invalid_frame();
    }

    UniversalCodeReaderOptions options;
    options.maximum_symbols = 4U;
    options.maximum_payload_bytes = kLocalDropMaximumQrPayloadBytes;
    options.try_harder = false;
    options.try_rotate = true;
    options.try_invert = false;
    options.try_downscale = false;
    const CodeImageView image{frame.rgb24, frame.width, frame.height, frame.row_stride,
                              CodeImagePixelFormat::rgb24};
    auto result = decode_universal_codes(image, options, cancellation);
    if (auto* failure = std::get_if<OperationError>(&result)) {
        if (failure->code == OperationErrorCode::cancelled) return *failure;
        return OperationError{failure->code, "The bounded camera frame could not be decoded."};
    }

    auto report = std::get<UniversalCodeReaderReport>(std::move(result));
    DecodedCodesWiper codes_wiper{report.codes};
    if (report.results_truncated) return std::optional<std::string>{};
    std::optional<std::string> invitation;
    for (const auto& code : report.codes) {
        if (!is_qr_code_format(code.format) || code.payload_truncated || code.text.empty() ||
            code.text.size() > kLocalDropMaximumQrPayloadBytes) continue;
        if (invitation) return std::optional<std::string>{};
        invitation = code.text;
    }
    if (cancellation.stop_requested())
        return OperationError{OperationErrorCode::cancelled, "Camera QR scanning was cancelled."};
    return invitation;
}

OperationResult<std::string> scan_local_drop_camera_invitation(
    LocalDropCameraFrameSource& source, std::stop_token cancellation) {
    const auto deadline = std::chrono::steady_clock::now() + kLocalDropCameraMaximumSession;
    auto next_capture = std::chrono::steady_clock::now();
    std::size_t frames{};
    while (frames < kLocalDropCameraMaximumFrames) {
        if (cancellation.stop_requested())
            return OperationError{OperationErrorCode::cancelled, "Camera QR scanning was cancelled."};
        auto current = std::chrono::steady_clock::now();
        if (current >= deadline) return session_timeout();
        if (current < next_capture) {
            wait_until_or_cancel(std::min(next_capture, deadline), cancellation);
            if (cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Camera QR scanning was cancelled."};
            current = std::chrono::steady_clock::now();
            if (current >= deadline) return session_timeout();
        }

        auto capture = source.next_frame(deadline, cancellation);
        if (const auto* failure = std::get_if<OperationError>(&capture)) {
            if (failure->code == OperationErrorCode::cancelled || cancellation.stop_requested())
                return OperationError{OperationErrorCode::cancelled, "Camera QR scanning was cancelled."};
            if (std::chrono::steady_clock::now() >= deadline) return session_timeout();
            return *failure;
        }
        auto frame_result = std::get<std::optional<LocalDropCameraFrame>>(std::move(capture));
        if (!frame_result) return session_timeout();
        ++frames;
        auto invitation_result = decode_local_drop_camera_frame(*frame_result, cancellation);
        frame_result.reset();
        if (const auto* failure = std::get_if<OperationError>(&invitation_result)) return *failure;
        auto invitation = std::get<std::optional<std::string>>(std::move(invitation_result));
        if (invitation) return std::move(*invitation);
        next_capture = std::chrono::steady_clock::now() + kLocalDropCameraMinimumFrameInterval;
    }
    return session_timeout();
}

} // namespace nudglet::diagnostics
