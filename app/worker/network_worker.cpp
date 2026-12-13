// SPDX-License-Identifier: GPL-3.0-only
#include "nudglet/diagnostics/public_http_hop.h"
#include "nudglet/workers/network_worker_protocol.h"
#include "nudglet/workers/worker_protocol.h"

#include <curl/curl.h>
#include <nlohmann/json.hpp>

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#include <fcntl.h>
#include <io.h>
#endif

namespace {

using Json = nlohmann::json;
using nudglet::OperationError;
using nudglet::OperationErrorCode;
using nudglet::OperationResult;
using nudglet::diagnostics::perform_public_http_hop;
using nudglet::diagnostics::PublicHttpHopResponse;
using nudglet::workers::NetworkWorkerHopRequest;
using nudglet::workers::WorkerFrameDecoder;
using nudglet::workers::WorkerMessage;
using nudglet::workers::WorkerMessageType;
using namespace nudglet::workers;

inline constexpr std::size_t kMaximumRequestBytes = 1U << 20U;

struct CurlUrlDeleter {
    void operator()(CURLU* url) const noexcept { curl_url_cleanup(url); }
};
using CurlUrl = std::unique_ptr<CURLU, CurlUrlDeleter>;

// Resolves the Location header against the request URL, then removes user information, query,
// and fragment so that credentials and query values never leave the worker.
[[nodiscard]] std::optional<std::string> sanitized_location(std::string_view base_url,
                                                           std::string_view location) {
    if (location.empty() || location.size() > kNetworkWorkerMaximumLocationBytes) return std::nullopt;
    CurlUrl parsed(curl_url());
    if (!parsed) return std::nullopt;
    if (curl_url_set(parsed.get(), CURLUPART_URL, std::string(base_url).c_str(), 0) != CURLUE_OK) {
        return std::nullopt;
    }
    if (curl_url_set(parsed.get(), CURLUPART_URL, std::string(location).c_str(), 0) != CURLUE_OK) {
        return std::nullopt;
    }
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_USER, nullptr, 0));
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_PASSWORD, nullptr, 0));
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_QUERY, nullptr, 0));
    static_cast<void>(curl_url_set(parsed.get(), CURLUPART_FRAGMENT, nullptr, 0));
    char* value = nullptr;
    if (curl_url_get(parsed.get(), CURLUPART_URL, &value, 0) != CURLUE_OK || value == nullptr) {
        return std::nullopt;
    }
    std::string result(value);
    curl_free(value);
    if (result.empty() || result.size() > kNetworkWorkerMaximumLocationBytes) return std::nullopt;
    return result;
}

[[nodiscard]] OperationResult<Json> process_request(const NetworkWorkerHopRequest& request) {
    // Consent was already verified from the explicit request field, so the bounded core hop is
    // told network access is confirmed. The core hop revalidates the URL, rejects private
    // destinations, disables redirect following, and bounds headers, body, and duration.
    auto response =
        perform_public_http_hop(request.url, true,
                                std::chrono::milliseconds{kNetworkWorkerHopTimeoutMilliseconds});
    if (const auto* failure = std::get_if<OperationError>(&response)) return *failure;
    const auto& hop = std::get<PublicHttpHopResponse>(response);
    std::optional<std::string> location;
    if (hop.location.has_value()) location = sanitized_location(request.url, *hop.location);
    return Json{{"protocol_version", kNetworkWorkerProtocolVersion},
                {"status_code", hop.status_code},
                {"location", location.has_value() ? Json(*location) : Json(nullptr)}};
}

[[nodiscard]] const char* error_code_name(OperationErrorCode code) noexcept {
    switch (code) {
    case OperationErrorCode::invalid_input: return "invalid_input";
    case OperationErrorCode::not_found: return "not_found";
    case OperationErrorCode::permission_denied: return "permission_denied";
    case OperationErrorCode::io_error: return "io_error";
    case OperationErrorCode::cancelled: return "cancelled";
    case OperationErrorCode::unsupported: return "unsupported";
    case OperationErrorCode::internal_error: return "internal_error";
    }
    return "internal_error";
}

[[nodiscard]] bool write_frame(WorkerMessageType type, std::string_view request_id, const Json& payload) {
    try {
        const auto encoded = payload.dump(-1, ' ', false, Json::error_handler_t::strict);
        auto frame = nudglet::workers::encode_worker_frame(
            WorkerMessage{nudglet::workers::kWorkerProtocolVersion, type, std::string(request_id), encoded});
        const auto* bytes = std::get_if<std::vector<std::uint8_t>>(&frame);
        if (bytes == nullptr) return false;
        std::cout.write(reinterpret_cast<const char*>(bytes->data()), static_cast<std::streamsize>(bytes->size()));
        std::cout.flush();
        return static_cast<bool>(std::cout);
    } catch (const Json::exception&) {
        return false;
    }
}

[[nodiscard]] bool send_error(std::string_view request_id, OperationError failure) {
    if (failure.message.empty() || failure.message.size() > 512U) {
        failure = OperationError{OperationErrorCode::internal_error,
                                 "The isolated local network worker could not complete the operation."};
    }
    return write_frame(WorkerMessageType::error, request_id,
                       Json{{"protocol_version", kNetworkWorkerProtocolVersion},
                            {"code", error_code_name(failure.code)},
                            {"message", failure.message}});
}

[[nodiscard]] bool read_request_frames(std::vector<WorkerMessage>& messages) {
    WorkerFrameDecoder decoder;
    std::array<std::uint8_t, 8U << 10U> buffer{};
    std::size_t received_bytes = 0U;
    while (std::cin) {
        std::cin.read(reinterpret_cast<char*>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
        const auto read_count = std::cin.gcount();
        if (read_count < 0) return false;
        const auto amount = static_cast<std::size_t>(read_count);
        if (amount == 0U) break;
        if (amount > kMaximumRequestBytes - received_bytes) return false;
        received_bytes += amount;
        auto decoded = decoder.feed(std::span<const std::uint8_t>(buffer.data(), amount));
        auto* values = std::get_if<std::vector<WorkerMessage>>(&decoded);
        if (values == nullptr || values->size() > 2U - messages.size()) return false;
        messages.insert(messages.end(), std::make_move_iterator(values->begin()),
                        std::make_move_iterator(values->end()));
    }
    return !std::cin.bad() && decoder.buffered_bytes() == 0U && messages.size() == 2U &&
           messages[0].type == WorkerMessageType::hello && messages[1].type == WorkerMessageType::request &&
           messages[0].request_id == messages[1].request_id;
}

} // namespace

int main() {
#if defined(_WIN32)
    if (_setmode(_fileno(stdin), _O_BINARY) == -1 || _setmode(_fileno(stdout), _O_BINARY) == -1) return 2;
#endif
    std::vector<WorkerMessage> messages;
    if (!read_request_frames(messages)) return 2;
    const auto& request_message = messages[1];
    if (!write_frame(WorkerMessageType::hello, request_message.request_id, Json::object())) return 3;
    auto parsed = decode_network_worker_hop_request(request_message.payload_json);
    if (const auto* failure = std::get_if<OperationError>(&parsed)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    auto result = process_request(std::get<NetworkWorkerHopRequest>(parsed));
    if (const auto* failure = std::get_if<OperationError>(&result)) {
        return send_error(request_message.request_id, *failure) ? 0 : 3;
    }
    return write_frame(WorkerMessageType::result, request_message.request_id,
                       std::get<Json>(std::move(result)))
               ? 0
               : 3;
}
