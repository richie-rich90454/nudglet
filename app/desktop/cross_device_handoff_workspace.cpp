// SPDX-License-Identifier: GPL-3.0-only
#include "cross_device_handoff_workspace.h"

#include "cross_device_handoff_inbound_provider.h"

#include "nudglet/diagnostics/cross_device_handoff.h"
#include "nudglet/diagnostics/ffmpeg_image_decoder.h"
#include "nudglet/diagnostics/local_network_drop_handoff_adapter.h"
#include "nudglet/diagnostics/local_network_drop_handoff_receiver.h"
#include "nudglet/diagnostics/private_file_local_drop_staging_sink.h"
#include "nudglet/diagnostics/qr_barcode_payload_builder.h"
#include "nudglet/diagnostics/universal_code_reader.h"
#include "nudglet/platform/local_drop_transport.h"

#include <FL/Fl.H>
#include <FL/Fl_Box.H>
#include <FL/Fl_Button.H>
#include <FL/Fl_Check_Button.H>
#include <FL/Fl_Choice.H>
#include <FL/Fl_File_Chooser.H>
#include <FL/Fl_Group.H>
#include <FL/Fl_Hold_Browser.H>
#include <FL/Fl_Input.H>
#include <FL/Fl_Multiline_Input.H>
#include <FL/Fl_Native_File_Chooser.H>
#include <FL/Fl_RGB_Image.H>
#include <FL/Fl_Tabs.H>

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <stop_token>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace nudglet::desktop {
namespace {

using namespace std::chrono_literals;
using nudglet::diagnostics::CrossDeviceHandoffContent;
using nudglet::diagnostics::CrossDeviceHandoffFile;
using nudglet::diagnostics::CrossDeviceHandoffImage;
using nudglet::diagnostics::CrossDeviceHandoffKind;
using nudglet::diagnostics::CrossDeviceHandoffManifest;
using nudglet::diagnostics::CrossDeviceHandoffOperationResult;
using nudglet::diagnostics::CrossDeviceHandoffPayload;
using nudglet::diagnostics::CrossDeviceHandoffPrivacy;
using nudglet::diagnostics::CrossDeviceHandoffSelection;
using nudglet::diagnostics::CrossDeviceHandoffText;
using nudglet::diagnostics::LocalDropBytes;
using nudglet::diagnostics::LocalDropHandoffChannel;
using nudglet::diagnostics::LocalDropHandoffChannelProvider;
using nudglet::diagnostics::LocalDropHandoffOffer;
using nudglet::diagnostics::LocalDropManifest;
using nudglet::diagnostics::LocalDropPeerConfirmation;
using nudglet::diagnostics::NativeLocalDropListener;
using nudglet::diagnostics::NativeLocalDropRecordTransport;
using nudglet::diagnostics::PrivateFileLocalDropStagingSink;

constexpr std::size_t kMaximumDrafts = 32U;
constexpr std::uint64_t kMaximumPayloadBytes = 64ULL << 20U;
constexpr std::uint64_t kMaximumTotalBytes = 128ULL << 20U;
constexpr std::size_t kMaximumTextBytes = 64U << 10U;
constexpr std::size_t kMaximumResultBytes = 1U << 20U;
constexpr std::size_t kMaximumInviteBytes = nudglet::diagnostics::kLocalDropMaximumQrPayloadBytes;
constexpr std::size_t kReadChunkBytes = 64U << 10U;
constexpr std::size_t kMaximumPromptBytes = 24U << 10U;
constexpr double kPollIntervalSeconds = 0.10;

enum class PromptKind { none, peer, offer };

struct PromptSnapshot {
    PromptKind kind{PromptKind::none};
    std::uint64_t id{};
    std::string text;
};

class ConsentBroker final {
public:
    [[nodiscard]] bool request(PromptKind kind, std::string text, std::uint64_t id,
                               std::chrono::system_clock::time_point deadline,
                               std::stop_token cancellation) {
        std::unique_lock lock(mutex_);
        pending_ = {kind, id, std::move(text)};
        response_.reset();
        while (!cancellation.stop_requested() && std::chrono::system_clock::now() < deadline && !response_) {
            condition_.wait_for(lock, 150ms);
        }
        const bool accepted = !cancellation.stop_requested() &&
                              std::chrono::system_clock::now() < deadline && response_.value_or(false);
        pending_ = {};
        response_.reset();
        return accepted;
    }

    [[nodiscard]] PromptSnapshot snapshot() const {
        std::lock_guard lock(mutex_);
        return pending_;
    }

    void answer(std::uint64_t id, bool accepted) {
        std::lock_guard lock(mutex_);
        if (pending_.kind == PromptKind::none || pending_.id != id) return;
        response_ = accepted;
        condition_.notify_all();
    }

    void cancel() {
        std::lock_guard lock(mutex_);
        response_ = false;
        condition_.notify_all();
    }

private:
    mutable std::mutex mutex_;
    std::condition_variable condition_;
    PromptSnapshot pending_;
    std::optional<bool> response_;
};

struct InvitationQr {
    std::uint32_t width{};
    std::uint32_t height{};
    std::vector<unsigned char> rgb;
    ~InvitationQr() { std::fill(rgb.begin(), rgb.end(), 0U); }
};

struct SharedState {
    mutable std::mutex mutex;
    ConsentBroker consent;
    bool busy{};
    std::uint64_t prompt_sequence{};
    std::string status{"Compose selected content. A paired native desktop channel is required to transfer it."};
    std::string invitation;
    std::string decoded_invitation;
    std::chrono::system_clock::time_point invitation_expiry{};
    std::shared_ptr<InvitationQr> qr;
};

struct Draft {
    enum class Source { file, image, text, link, operation_result } source{Source::text};
    std::string id;
    std::string display_name;
    std::string media_type;
    CrossDeviceHandoffPrivacy privacy{CrossDeviceHandoffPrivacy::personal_data};
    std::filesystem::path path;
    std::string body;
    std::uint64_t displayed_bytes{};
};

void wipe_drafts(std::vector<Draft>& drafts) noexcept;

struct ReadResult {
    std::optional<nudglet::OperationErrorCode> error;
    std::vector<std::uint8_t> bytes;
    ReadResult() = default;
    ReadResult(std::optional<nudglet::OperationErrorCode> result_error, std::vector<std::uint8_t> result_bytes)
        : error(result_error), bytes(std::move(result_bytes)) {}
    ReadResult(ReadResult&&) noexcept = default;
    ReadResult& operator=(ReadResult&&) noexcept = default;
    ReadResult(const ReadResult&) = delete;
    ReadResult& operator=(const ReadResult&) = delete;
    ~ReadResult() { std::fill(bytes.begin(), bytes.end(), 0U); }
};

void wipe(std::string& value) noexcept {
    std::fill(value.begin(), value.end(), '\0');
    value.clear();
}

void wipe_content(CrossDeviceHandoffContent& content) noexcept {
    std::visit([](auto& value) {
        using Value = std::decay_t<decltype(value)>;
        if constexpr (std::is_same_v<Value, CrossDeviceHandoffFile> ||
                      std::is_same_v<Value, CrossDeviceHandoffImage>) {
            std::fill(value.bytes.begin(), value.bytes.end(), 0U);
            value.bytes.clear();
            wipe(value.filename);
        } else if constexpr (std::is_same_v<Value, CrossDeviceHandoffText>) {
            wipe(value.text);
        } else if constexpr (std::is_same_v<Value, nudglet::diagnostics::CrossDeviceHandoffLink>) {
            wipe(value.uri);
        } else {
            wipe(value.operation_id);
            wipe(value.json_result);
        }
    }, content);
}

struct PayloadWiper {
    std::vector<CrossDeviceHandoffPayload>& values;
    ~PayloadWiper() {
        for (auto& value : values) {
            wipe(value.id);
            wipe_content(value.content);
        }
    }
};

struct DraftWiper {
    std::vector<Draft>& values;
    ~DraftWiper() { wipe_drafts(values); }
};

struct StringWiper {
    std::string& value;
    ~StringWiper() { wipe(value); }
};

void wipe_drafts(std::vector<Draft>& drafts) noexcept {
    for (auto& draft : drafts) {
        wipe(draft.id);
        wipe(draft.display_name);
        wipe(draft.media_type);
        wipe(draft.body);
        draft.path.clear();
    }
    drafts.clear();
}

[[nodiscard]] std::string path_utf8(const std::filesystem::path& path) {
    const auto value = path.generic_u8string();
    return {reinterpret_cast<const char*>(value.data()), value.size()};
}

[[nodiscard]] std::string safe_display(std::string_view text) {
    static constexpr char hex[] = "0123456789ABCDEF";
    std::string result;
    result.reserve(text.size());
    for (const char character : text) {
        const auto byte = static_cast<unsigned char>(character);
        if (byte < 0x20U || byte == 0x7fU) {
            result.append("\\x");
            result.push_back(hex[byte >> 4U]);
            result.push_back(hex[byte & 0x0fU]);
        } else {
            result.push_back(character);
        }
    }
    return result;
}

[[nodiscard]] std::string clipped(std::string value, std::size_t maximum) {
    if (value.size() <= maximum) return value;
    constexpr std::string_view marker = "\n[Preview truncated.]";
    value.resize(maximum > marker.size() ? maximum - marker.size() : 0U);
    value.append(marker);
    return value;
}

[[nodiscard]] bool valid_utf8(std::string_view value) noexcept {
    std::size_t index{};
    while (index < value.size()) {
        const auto first = static_cast<unsigned char>(value[index]);
        if (first <= 0x7fU) { ++index; continue; }
        std::size_t length{};
        std::uint32_t code_point{};
        if (first >= 0xc2U && first <= 0xdfU) { length = 2U; code_point = first & 0x1fU; }
        else if (first >= 0xe0U && first <= 0xefU) { length = 3U; code_point = first & 0x0fU; }
        else if (first >= 0xf0U && first <= 0xf4U) { length = 4U; code_point = first & 0x07U; }
        else return false;
        if (value.size() - index < length) return false;
        for (std::size_t offset = 1U; offset < length; ++offset) {
            const auto next = static_cast<unsigned char>(value[index + offset]);
            if ((next & 0xc0U) != 0x80U) return false;
            if (offset == 1U && ((first == 0xe0U && next < 0xa0U) ||
                                 (first == 0xedU && next > 0x9fU) ||
                                 (first == 0xf0U && next < 0x90U) ||
                                 (first == 0xf4U && next > 0x8fU))) return false;
            code_point = (code_point << 6U) | (next & 0x3fU);
        }
        if (code_point > 0x10ffffU || (code_point >= 0xd800U && code_point <= 0xdfffU)) return false;
        index += length;
    }
    return true;
}

[[nodiscard]] bool append_json_string(std::string& output, std::string_view value,
                                      std::size_t maximum_bytes) {
    if (!valid_utf8(value) || output.size() >= maximum_bytes) return false;
    output.push_back('"');
    static constexpr char hex[] = "0123456789abcdef";
    for (const unsigned char byte : value) {
        std::string_view escaped;
        switch (byte) {
        case '"': escaped = "\\\""; break;
        case '\\': escaped = "\\\\"; break;
        case '\b': escaped = "\\b"; break;
        case '\f': escaped = "\\f"; break;
        case '\n': escaped = "\\n"; break;
        case '\r': escaped = "\\r"; break;
        case '\t': escaped = "\\t"; break;
        default: break;
        }
        if (!escaped.empty()) {
            if (escaped.size() > maximum_bytes - output.size()) return false;
            output.append(escaped);
        } else if (byte < 0x20U) {
            if (maximum_bytes - output.size() < 6U) return false;
            output.append("\\u00");
            output.push_back(hex[byte >> 4U]);
            output.push_back(hex[byte & 0x0fU]);
        } else {
            if (output.size() == maximum_bytes) return false;
            output.push_back(static_cast<char>(byte));
        }
    }
    if (output.size() == maximum_bytes) return false;
    output.push_back('"');
    return true;
}

[[nodiscard]] std::string result_message(const nudglet::OperationError& failure) {
    return clipped(failure.message, 700U);
}

[[nodiscard]] std::string_view handoff_kind_label(LocalDropManifest::PayloadKind kind) noexcept {
    switch (kind) {
    case LocalDropManifest::PayloadKind::file: return "file";
    case LocalDropManifest::PayloadKind::text: return "text";
    case LocalDropManifest::PayloadKind::link: return "link";
    case LocalDropManifest::PayloadKind::image: return "image";
    case LocalDropManifest::PayloadKind::operation_result: return "operation result";
    }
    return "unknown";
}

[[nodiscard]] std::string_view handoff_privacy_label(nudglet::diagnostics::LocalDropHandoffPrivacy privacy) noexcept {
    switch (privacy) {
    case nudglet::diagnostics::LocalDropHandoffPrivacy::public_content: return "public";
    case nudglet::diagnostics::LocalDropHandoffPrivacy::personal_data: return "personal";
    case nudglet::diagnostics::LocalDropHandoffPrivacy::sensitive_data: return "sensitive";
    }
    return "restricted or unknown";
}

[[nodiscard]] bool known_handoff_privacy(nudglet::diagnostics::LocalDropHandoffPrivacy privacy) noexcept {
    return privacy == nudglet::diagnostics::LocalDropHandoffPrivacy::public_content ||
           privacy == nudglet::diagnostics::LocalDropHandoffPrivacy::personal_data ||
           privacy == nudglet::diagnostics::LocalDropHandoffPrivacy::sensitive_data;
}

[[nodiscard]] bool safe_basename(std::string_view name) {
    return !name.empty() && name.size() <= 255U &&
           std::none_of(name.begin(), name.end(), [](unsigned char byte) {
               return byte < 0x20U || byte == 0x7fU || byte == '/' || byte == '\\';
           }) && name != "." && name != "..";
}

[[nodiscard]] bool image_signature_matches(std::span<const std::uint8_t> bytes, std::string_view media_type) {
    const auto starts = [bytes](std::span<const std::uint8_t> signature) {
        return bytes.size() >= signature.size() && std::equal(signature.begin(), signature.end(), bytes.begin());
    };
    if (media_type == "image/png") {
        static constexpr std::array<std::uint8_t, 8U> signature{0x89U, 'P', 'N', 'G', 0x0dU, 0x0aU, 0x1aU, 0x0aU};
        return starts(signature);
    }
    if (media_type == "image/jpeg") return bytes.size() >= 3U && bytes[0] == 0xffU && bytes[1] == 0xd8U && bytes[2] == 0xffU;
    if (media_type == "image/gif") return bytes.size() >= 6U &&
        (std::equal(bytes.begin(), bytes.begin() + 6, "GIF87a") || std::equal(bytes.begin(), bytes.begin() + 6, "GIF89a"));
    if (media_type == "image/webp") return bytes.size() >= 12U &&
        std::equal(bytes.begin(), bytes.begin() + 4, "RIFF") && std::equal(bytes.begin() + 8, bytes.begin() + 12, "WEBP");
    if (media_type == "image/bmp") return bytes.size() >= 2U && bytes[0] == 'B' && bytes[1] == 'M';
    return false;
}

[[nodiscard]] ReadResult read_local_file(const std::filesystem::path& path, std::uint64_t maximum,
                                         std::stop_token cancellation) {
    if (cancellation.stop_requested()) return {nudglet::OperationErrorCode::cancelled, {}};
    std::error_code error;
    const auto absolute = std::filesystem::absolute(path, error).lexically_normal();
    if (error || !absolute.is_absolute()) return {nudglet::OperationErrorCode::invalid_input, {}};
    std::filesystem::path component;
    for (const auto& part : absolute) {
        component /= part;
        const auto status = std::filesystem::symlink_status(component, error);
        if (error || std::filesystem::is_symlink(status))
            return {nudglet::OperationErrorCode::unsupported, {}};
    }
    ReadResult result;
#if defined(_WIN32)
    const auto root = absolute.root_path();
    if (!root.empty() && GetDriveTypeW(root.c_str()) == DRIVE_REMOTE)
        return {nudglet::OperationErrorCode::unsupported, {}};
    HANDLE handle = CreateFileW(absolute.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT |
                                    FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return {nudglet::OperationErrorCode::io_error, {}};
    struct Guard { HANDLE value; ~Guard() { if (value != INVALID_HANDLE_VALUE) CloseHandle(value); } } guard{handle};
    BY_HANDLE_FILE_INFORMATION initial{};
    if (GetFileType(handle) != FILE_TYPE_DISK || GetFileInformationByHandle(handle, &initial) == 0 ||
        (initial.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) != 0U)
        return {nudglet::OperationErrorCode::unsupported, {}};
    const auto size = (static_cast<std::uint64_t>(initial.nFileSizeHigh) << 32U) | initial.nFileSizeLow;
    if (size > maximum || size > std::numeric_limits<std::size_t>::max())
        return {nudglet::OperationErrorCode::invalid_input, {}};
    result.bytes.resize(static_cast<std::size_t>(size));
    std::size_t offset{};
    while (offset < result.bytes.size()) {
        if (cancellation.stop_requested()) return {nudglet::OperationErrorCode::cancelled, {}};
        const DWORD wanted = static_cast<DWORD>(std::min<std::size_t>(result.bytes.size() - offset, kReadChunkBytes));
        DWORD received{};
        if (ReadFile(handle, result.bytes.data() + offset, wanted, &received, nullptr) == 0 || received == 0U)
            return {nudglet::OperationErrorCode::io_error, {}};
        offset += received;
    }
    unsigned char extra{};
    DWORD extra_read{};
    if (ReadFile(handle, &extra, 1U, &extra_read, nullptr) == 0 || extra_read != 0U)
        return {nudglet::OperationErrorCode::io_error, {}};
    BY_HANDLE_FILE_INFORMATION final{};
    if (GetFileInformationByHandle(handle, &final) == 0 || initial.nFileSizeHigh != final.nFileSizeHigh ||
        initial.nFileSizeLow != final.nFileSizeLow ||
        CompareFileTime(&initial.ftLastWriteTime, &final.ftLastWriteTime) != 0)
        return {nudglet::OperationErrorCode::io_error, {}};
#else
    int flags = O_RDONLY | O_NONBLOCK;
#ifdef O_CLOEXEC
    flags |= O_CLOEXEC;
#endif
#ifdef O_NOFOLLOW
    flags |= O_NOFOLLOW;
#endif
    const int descriptor = ::open(absolute.c_str(), flags);
    if (descriptor < 0) return {errno == ELOOP ? nudglet::OperationErrorCode::unsupported :
                                                nudglet::OperationErrorCode::io_error, {}};
    struct Guard { int value; ~Guard() { if (value >= 0) ::close(value); } } guard{descriptor};
    struct stat initial{};
    if (::fstat(descriptor, &initial) != 0 || !S_ISREG(initial.st_mode) || initial.st_size < 0 ||
        static_cast<std::uint64_t>(initial.st_size) > maximum ||
        static_cast<std::uint64_t>(initial.st_size) > std::numeric_limits<std::size_t>::max())
        return {nudglet::OperationErrorCode::invalid_input, {}};
    result.bytes.resize(static_cast<std::size_t>(initial.st_size));
    std::size_t offset{};
    while (offset < result.bytes.size()) {
        if (cancellation.stop_requested()) return {nudglet::OperationErrorCode::cancelled, {}};
        const auto wanted = std::min(result.bytes.size() - offset, kReadChunkBytes);
        const auto received = ::read(descriptor, result.bytes.data() + offset, wanted);
        if (received < 0) {
            if (errno == EINTR) continue;
            return {nudglet::OperationErrorCode::io_error, {}};
        }
        if (received == 0) return {nudglet::OperationErrorCode::io_error, {}};
        offset += static_cast<std::size_t>(received);
    }
    unsigned char extra{};
    ssize_t extra_read{};
    do { extra_read = ::read(descriptor, &extra, 1U); } while (extra_read < 0 && errno == EINTR);
    struct stat final{};
    if (extra_read != 0 || ::fstat(descriptor, &final) != 0 || final.st_size != initial.st_size ||
        final.st_mtime != initial.st_mtime || final.st_ctime != initial.st_ctime)
        return {nudglet::OperationErrorCode::io_error, {}};
#if defined(__APPLE__)
    if (final.st_mtimespec.tv_nsec != initial.st_mtimespec.tv_nsec ||
        final.st_ctimespec.tv_nsec != initial.st_ctimespec.tv_nsec)
        return {nudglet::OperationErrorCode::io_error, {}};
#elif defined(__linux__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__OpenBSD__)
    if (final.st_mtim.tv_nsec != initial.st_mtim.tv_nsec ||
        final.st_ctim.tv_nsec != initial.st_ctim.tv_nsec)
        return {nudglet::OperationErrorCode::io_error, {}};
#endif
#endif
    return result;
}

[[nodiscard]] bool send_record(NativeLocalDropRecordTransport& transport,
                               std::span<const std::uint8_t> record, std::stop_token cancellation) {
    if (record.empty() || record.size() > nudglet::diagnostics::kLocalDropMaximumEncryptedRecordBytes ||
        cancellation.stop_requested()) return false;
    auto sent = transport.send_record(record, cancellation);
    return std::holds_alternative<std::size_t>(sent) && std::get<std::size_t>(sent) == record.size();
}

[[nodiscard]] std::string peer_prompt(const LocalDropPeerConfirmation& peer) {
    return clipped("The invitation peer has been authenticated. Compare the six-digit safety code with the intended desktop in person.\n\nPeer: " +
        safe_display(peer.device_name) + "\nSafety code: " + safe_display(peer.confirmation_code) +
        "\n\nConfirm only if you initiated this transfer and both codes match.", kMaximumPromptBytes);
}

class ScopedDeadlineCancellation final {
public:
    ScopedDeadlineCancellation(std::stop_token parent, std::chrono::system_clock::time_point deadline)
        : parent_callback_(parent, std::function<void()>([this] { source_.request_stop(); })),
          timer_([this, deadline](std::stop_token timer_token) {
              std::mutex mutex;
              std::condition_variable_any condition;
              std::unique_lock lock(mutex);
              condition.wait_until(lock, timer_token, deadline, [] { return false; });
              if (!timer_token.stop_requested()) source_.request_stop();
          }) {}
    ~ScopedDeadlineCancellation() { timer_.request_stop(); }
    ScopedDeadlineCancellation(const ScopedDeadlineCancellation&) = delete;
    ScopedDeadlineCancellation& operator=(const ScopedDeadlineCancellation&) = delete;
    [[nodiscard]] std::stop_token token() const noexcept { return source_.get_token(); }
private:
    std::stop_source source_;
    std::stop_callback<std::function<void()>> parent_callback_;
    std::jthread timer_;
};

class JoinChannel final : public LocalDropHandoffChannel {
public:
    JoinChannel(std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession> session,
                std::unique_ptr<NativeLocalDropRecordTransport> transport)
        : session_(std::move(session)), transport_(std::move(transport)) {}
    nudglet::diagnostics::SecureLocalDropSession& secure_session() noexcept override { return *session_; }
    NativeLocalDropRecordTransport& record_transport() noexcept override { return *transport_; }
private:
    std::unique_ptr<nudglet::diagnostics::SecureLocalDropSession> session_;
    std::unique_ptr<NativeLocalDropRecordTransport> transport_;
};

class DesktopJoinProvider final : public LocalDropHandoffChannelProvider {
public:
    DesktopJoinProvider(std::shared_ptr<SharedState> state, std::string invitation, std::string device_name)
        : state_(std::move(state)), invitation_(std::move(invitation)), device_name_(std::move(device_name)) {}
    ~DesktopJoinProvider() override { wipe(invitation_); }

    nudglet::OperationResult<std::unique_ptr<LocalDropHandoffChannel>> open_paired_channel(
        const CrossDeviceHandoffManifest&, const CrossDeviceHandoffSelection&,
        std::stop_token cancellation) override {
        using namespace nudglet::diagnostics;
        auto pairing_result = LocalDropJoinPairing::begin(invitation_, device_name_);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&pairing_result)) return *failure;
        auto pairing = std::get<std::unique_ptr<LocalDropJoinPairing>>(std::move(pairing_result));
        {
            std::lock_guard lock(state_->mutex);
            state_->invitation_expiry = pairing->expires_at();
            state_->status = "Connecting to the invited desktop. The one-use invitation expiry is enforced automatically.";
        }
        ScopedDeadlineCancellation deadline(cancellation, pairing->expires_at());
        const auto token = deadline.token();
        auto factory = nudglet::platform::make_native_local_drop_transport_factory();
        if (!factory) return nudglet::OperationError{nudglet::OperationErrorCode::unsupported,
                                                      "Native local transfer is unavailable on this build."};
        auto connected = factory->connect(pairing->host_numeric_address(), pairing->host_port(), pairing->expires_at(), token);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&connected)) return *failure;
        auto transport = std::get<std::unique_ptr<NativeLocalDropRecordTransport>>(std::move(connected));
        if (!transport) return nudglet::OperationError{nudglet::OperationErrorCode::io_error,
                                                       "The paired local connection was not created."};
        if (!send_record(*transport, pairing->request_record(), token)) {
            transport->close();
            return nudglet::OperationError{OperationErrorCode::io_error, "The pairing request could not be delivered."};
        }
        auto approval_record = transport->receive_record(kLocalDropMaximumPairingRecordBytes, token);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&approval_record)) {
            transport->close();
            return *failure;
        }
        auto peer_result = pairing->receive_approval(std::get<LocalDropBytes>(approval_record));
        if (const auto* failure = std::get_if<nudglet::OperationError>(&peer_result)) {
            transport->close();
            return *failure;
        }
        const auto peer = std::get<LocalDropPeerConfirmation>(std::move(peer_result));
        std::uint64_t prompt_id{};
        {
            std::lock_guard lock(state_->mutex);
            prompt_id = ++state_->prompt_sequence;
        }
        const bool accepted = state_->consent.request(PromptKind::peer, peer_prompt(peer), prompt_id,
                                                       pairing->expires_at(), token);
        auto commit = pairing->confirm_peer(pairing->confirmation_code(), accepted);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&commit)) {
            transport->close();
            return *failure;
        }
        if (!send_record(*transport, std::get<LocalDropBytes>(commit), token)) {
            transport->close();
            return nudglet::OperationError{OperationErrorCode::io_error,
                                            "The pairing confirmation could not be delivered."};
        }
        if (!accepted) {
            transport->close();
            return nudglet::OperationError{OperationErrorCode::cancelled, "The peer pairing was declined."};
        }
        auto marked = pairing->mark_commit_sent();
        if (const auto* failure = std::get_if<nudglet::OperationError>(&marked)) {
            transport->close();
            return *failure;
        }
        auto ack = transport->receive_record(kLocalDropMaximumPairingRecordBytes, token);
        if (const auto* failure = std::get_if<nudglet::OperationError>(&ack)) {
            transport->close();
            return *failure;
        }
        auto session_result = pairing->receive_acknowledgement(std::get<LocalDropBytes>(ack));
        if (const auto* failure = std::get_if<nudglet::OperationError>(&session_result)) {
            transport->close();
            return *failure;
        }
        auto session = std::get<std::unique_ptr<SecureLocalDropSession>>(std::move(session_result));
        if (!session || !session->paired_peer_verified() || !session->peer_explicitly_confirmed() ||
            !session->encrypted_transport()) {
            transport->close();
            if (session) session->cancel();
            return nudglet::OperationError{OperationErrorCode::permission_denied,
                                            "The pairing did not establish a confirmed encrypted session."};
        }
        return std::unique_ptr<LocalDropHandoffChannel>(new JoinChannel(std::move(session), std::move(transport)));
    }

private:
    std::shared_ptr<SharedState> state_;
    std::string invitation_;
    std::string device_name_;
};

[[nodiscard]] std::shared_ptr<InvitationQr> make_qr(std::string_view payload, std::string& error) {
    using namespace nudglet::diagnostics;
    CodeBuildRequest request{PlainTextCodePayload{std::string(payload)}, CodeSymbology::qr_code,
                             QrErrorCorrection::quartile};
    CodeBuilderOptions options;
    options.maximum_payload_bytes = kMaximumInviteBytes;
    options.maximum_pixels_per_symbol = 1U << 20U;
    auto result = build_code(request, options);
    if (const auto* failure = std::get_if<nudglet::OperationError>(&result)) {
        error = failure->message;
        return {};
    }
    auto artifact = std::get<CodeBuilderArtifact>(std::move(result));
    const auto pixels = static_cast<std::size_t>(artifact.width) * artifact.height;
    if (!artifact.decode_verified || artifact.width == 0U || artifact.height == 0U ||
        pixels > options.maximum_pixels_per_symbol || artifact.luminance_pixels.size() != pixels ||
        pixels > std::numeric_limits<std::size_t>::max() / 3U) {
        error = "The local QR invitation could not be verified for display.";
        return {};
    }
    auto image = std::make_shared<InvitationQr>();
    image->width = artifact.width;
    image->height = artifact.height;
    image->rgb.resize(pixels * 3U);
    for (std::size_t i = 0; i < pixels; ++i) {
        image->rgb[i * 3U] = artifact.luminance_pixels[i];
        image->rgb[i * 3U + 1U] = artifact.luminance_pixels[i];
        image->rgb[i * 3U + 2U] = artifact.luminance_pixels[i];
    }
    return image;
}

[[nodiscard]] std::string offer_review(const LocalDropHandoffOffer& offer, std::string& rejection) {
    using namespace nudglet::diagnostics;
    rejection.clear();
    if (offer.payloads.empty() || offer.payloads.size() > kMaximumDrafts) {
        rejection = "The offered selection exceeds the desktop item-count limit.";
        return rejection;
    }
    std::uint64_t total{};
    std::string text = "Authenticated offer from the paired device. No payload bytes are accepted until you accept this exact list.\n\n";
    for (std::size_t i = 0; i < offer.payloads.size(); ++i) {
        const auto& item = offer.payloads[i];
        if (item.total_bytes > kMaximumPayloadBytes || item.total_bytes > kMaximumTotalBytes - total ||
            !known_handoff_privacy(item.privacy) || handoff_kind_label(item.payload_kind) == "unknown") {
            rejection = "The offer exceeds the desktop size limit or uses a restricted privacy class.";
            return rejection;
        }
        total += item.total_bytes;
        text.append(std::to_string(i + 1U)).append(". ")
            .append(safe_display(item.display_name)).append(" — ")
            .append(std::string(handoff_kind_label(item.payload_kind))).append(" — ")
            .append(std::string(handoff_privacy_label(item.privacy))).append(" — ")
            .append(std::to_string(item.total_bytes)).append(" bytes — SHA-256 ");
        static constexpr char hex[] = "0123456789abcdef";
        for (std::size_t j = 0; j < 6U; ++j) {
            const auto byte = item.sha256[j];
            text.push_back(hex[byte >> 4U]);
            text.push_back(hex[byte & 0x0fU]);
        }
        text.append("…\n");
    }
    text.append("\nTotal: ").append(std::to_string(total)).append(" bytes. Every accepted item is saved as a separate inert file in the chosen folder. Existing names are never overwritten; each item is hash checked before publication. Nothing is opened or executed.");
    return clipped(std::move(text), kMaximumPromptBytes);
}

void make_caption(int x, int y, int width, const char* label) {
    auto* caption = new Fl_Box(x, y, width, 20, label);
    caption->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE);
    caption->labelfont(FL_HELVETICA_BOLD);
    caption->labelsize(12);
}

[[nodiscard]] Fl_Button* make_button(int x, int y, int width, const char* label, bool primary = false) {
    auto* button = new Fl_Button(x, y, width, 32, label);
    button->labelsize(12);
    if (primary) button->labelfont(FL_HELVETICA_BOLD);
    return button;
}

[[nodiscard]] std::optional<std::filesystem::path> choose_directory() {
    Fl_Native_File_Chooser chooser;
    chooser.title("Choose a local receive folder");
    chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
    chooser.options(Fl_Native_File_Chooser::NO_OPTIONS);
    if (chooser.show() != 0 || chooser.count() == 0) return std::nullopt;
    return std::filesystem::u8path(chooser.filename());
}

// One explicit snapshot of the system clipboard on the UI thread. No clipboard state is kept
// and nothing is watched between calls.
[[nodiscard]] std::optional<std::string> read_clipboard_text() {
    Fl_Input scratch(0, 0, 0, 0);
    Fl::paste(scratch, 0);
    const char* value = scratch.value();
    if (value == nullptr || *value == '\0') return std::nullopt;
    return std::string(value);
}

} // namespace

class CrossDeviceHandoffWorkspace::Impl final {
public:
    Impl(Fl_Tabs& parent, nudglet::diagnostics::CrossDeviceHandoffTransportAdapter* outbound,
         CrossDeviceHandoffInboundProvider* inbound,
         CrossDeviceHandoffWorkspace::LatestDashboardResult latest_dashboard_result,
         CrossDeviceHandoffWorkspace::ClipboardText clipboard_text,
         CrossDeviceHandoffWorkspace::InboundProviderFactory inbound_provider_factory)
        : parent_(&parent), state_(std::make_shared<SharedState>()), outbound_(outbound), inbound_(inbound),
          inbound_provider_factory_(std::move(inbound_provider_factory)),
          latest_dashboard_result_(std::move(latest_dashboard_result)),
          clipboard_text_(std::move(clipboard_text)) {
        if (inbound_ == nullptr && !inbound_provider_factory_) {
            inbound_provider_factory_ = [] { return make_native_cross_device_handoff_inbound_provider(); };
        }
        build_page();
        refresh_drafts();
        schedule_poll();
    }

    ~Impl() {
        if (poll_scheduled_) Fl::remove_timeout(poll_callback, this);
        state_->consent.cancel();
        if (worker_.joinable()) {
            worker_.request_stop();
            state_->consent.cancel();
            worker_.join();
        }
        if (name_) name_->value("");
        if (content_) content_->value("");
        if (invitation_) invitation_->value("");
        {
            std::lock_guard lock(state_->mutex);
            wipe(state_->invitation);
            wipe(state_->decoded_invitation);
            state_->qr.reset();
        }
        wipe_drafts(drafts_);
        if (qr_image_) qr_view_->image(nullptr);
        qr_image_.reset();
        displayed_qr_.reset();
        parent_->remove(page_);
        delete page_;
    }

private:
    enum class Action { add_item, add_file, add_image, remove_item, clear_items, scan_invitation, send, receive,
                        choose_directory, cancel, accept, decline, select_item, change_kind, paste_content,
                        add_dashboard_result, add_clipboard_text };
    struct ActionContext { Impl* owner{}; Action action{}; };

    static void poll_callback(void* raw) {
        auto* self = static_cast<Impl*>(raw);
        if (!self) return;
        self->poll_scheduled_ = false;
        self->poll_state();
        self->schedule_poll();
    }

    void schedule_poll() {
        if (poll_scheduled_) return;
        poll_scheduled_ = true;
        Fl::add_timeout(kPollIntervalSeconds, poll_callback, this);
    }

    static void action_callback(Fl_Widget*, void* raw) {
        auto* context = static_cast<ActionContext*>(raw);
        if (context && context->owner) context->owner->handle(context->action);
    }

    void bind(Fl_Widget* widget, Action action, std::size_t slot) {
        contexts_[slot] = {this, action};
        widget->callback(action_callback, &contexts_[slot]);
    }

    void build_page() {
        const int x = parent_->x();
        const int y = parent_->y();
        const int width = parent_->w();
        const int height = parent_->h();
        const int margin = 16;
        const int full = std::max(280, width - margin * 2);
        parent_->begin();
        page_ = new Fl_Group(x, y, width, height, "Cross-Device Handoff");
        page_->begin();
        auto* intro = new Fl_Box(x + margin, y + 10, full, 42,
            "Review and send selected files, text, links, images, or operation-result JSON between paired desktops. Clipboard text can be pasted into the typed-content editor or captured directly into review; the latest dashboard result can be added as a JSON draft. The receiver must confirm the exact offer before bytes are accepted.");
        intro->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        intro->labelsize(12);

        const int footer_h = 152;
        const int content_y = y + 58;
        const int content_h = std::max(280, height - footer_h - 66);
        tabs_ = new Fl_Tabs(x + margin, content_y, full, content_h);
        tabs_->begin();
        build_send_page(x + margin, content_y + 24, full, content_h - 24);
        build_receive_page(x + margin, content_y + 24, full, content_h - 24);
        tabs_->end();

        const int footer_y = y + height - footer_h;
        status_ = new Fl_Box(x + margin, footer_y, full - 100, 28, "No content leaves this device until both users confirm.");
        status_->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        cancel_ = make_button(x + width - margin - 92, footer_y, 92, "Cancel");
        bind(cancel_, Action::cancel, 10U);
        cancel_->deactivate();
        prompt_ = new Fl_Multiline_Input(x + margin, footer_y + 30, full - 216, 66, "Confirmation");
        prompt_->readonly(1);
        prompt_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);
        prompt_->hide();
        accept_ = make_button(x + width - margin - 202, footer_y + 31, 96, "Confirm", true);
        decline_ = make_button(x + width - margin - 96, footer_y + 31, 96, "Decline");
        bind(accept_, Action::accept, 11U);
        bind(decline_, Action::decline, 12U);
        accept_->hide();
        decline_->hide();
        auto* privacy = new Fl_Box(x + margin, footer_y + 100, full, 48,
            "Privacy: direct numeric-address transfer only (private IPv4, IPv6 ULA, or scoped link-local); no DNS, proxy, relay, or cloud. Clipboard text is pasted only into the typed-content editor on request. The injected latest dashboard result is captured only when explicitly added as a reviewable JSON draft. Both sources stay local until reviewed and separately approved for sending. Firewall policy can block LAN connections, and selected files may reside on mounted network storage. Received content is saved without overwriting, verified, and never opened or executed.");
        privacy->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        privacy->labelsize(10);
        page_->end();
        parent_->end();
    }

    void build_send_page(int x, int y, int width, int height) {
        send_page_ = new Fl_Group(x, y, width, height, "Send");
        send_page_->begin();
        const int margin = 10;
        const int left = x + margin;
        const int inner = width - margin * 2;
        make_caption(left, y + 4, 100, "Content type");
        kind_ = new Fl_Choice(left + 104, y + 3, 148, 26);
        kind_->add("Text"); kind_->add("Link"); kind_->add("File"); kind_->add("Image"); kind_->add("Operation result");
        kind_->value(0);
        bind(kind_, Action::change_kind, 0U);
        make_caption(left + 265, y + 4, 116, "Privacy class");
        privacy_ = new Fl_Choice(left + 380, y + 3, std::max(100, inner - 388), 26);
        privacy_->add("Public content"); privacy_->add("Personal data"); privacy_->add("Sensitive data"); privacy_->add("Restricted");
        privacy_->value(1);

        make_caption(left, y + 38, 110, "Name / operation ID");
        name_ = new Fl_Input(left + 114, y + 37, inner - 118, 26);
        name_->maximum_size(512);
        name_->value("Shared note");
        const int content_h = std::max(54, std::min(120, height / 4));
        content_ = new Fl_Multiline_Input(left, y + 68, inner, content_h, "Text, URL, or JSON content");
        content_->maximum_size(static_cast<int>(kMaximumResultBytes));
        content_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);

        const int action_y = y + 76 + content_h;
        add_ = make_button(left, action_y, 108, "Add typed item");
        add_file_ = make_button(left + 116, action_y, 112, "Choose file");
        add_image_ = make_button(left + 236, action_y, 112, "Choose image");
        remove_ = make_button(left + 356, action_y, 108, "Remove item");
        clear_ = make_button(left + 472, action_y, 92, "Clear list");
        bind(add_, Action::add_item, 1U); bind(add_file_, Action::add_file, 2U);
        bind(add_image_, Action::add_image, 3U); bind(remove_, Action::remove_item, 4U);
        bind(clear_, Action::clear_items, 5U);

        const int source_y = action_y + 36;
        paste_content_ = make_button(left, source_y, 192, "Paste into typed content");
        bind(paste_content_, Action::paste_content, 14U);
        add_dashboard_result_ = make_button(left + 202, source_y, 260,
            "Add latest dashboard result to review");
        bind(add_dashboard_result_, Action::add_dashboard_result, 15U);
        add_clipboard_text_ = make_button(left, source_y + 36, 192, "Add clipboard text to review");
        bind(add_clipboard_text_, Action::add_clipboard_text, 16U);

        const int list_y = source_y + 72;
        const int list_h = std::max(48, height - (list_y - y) - 214);
        drafts_browser_ = new Fl_Hold_Browser(left, list_y, inner, list_h, "Selected items");
        drafts_browser_->callback(action_callback, &contexts_[6]);
        contexts_[6] = {this, Action::select_item};
        preview_ = new Fl_Multiline_Input(left, list_y + list_h + 5, inner, 76, "Review selected item");
        preview_->readonly(1);
        preview_->wrap(Fl_Multiline_Input::WRAP_AT_BOUNDS, 0);

        const int footer = list_y + list_h + 86;
        make_caption(left, footer, 92, "Invitation");
        invitation_ = new Fl_Input(left + 90, footer - 2, std::max(96, inner - 330), 26);
        invitation_->maximum_size(static_cast<int>(kMaximumInviteBytes));
        invitation_->tooltip("Paste the one-use QR invitation from the receiving desktop. It is a short-lived bearer secret.");
        auto* scan = make_button(left + inner - 232, footer - 2, 100, "Read QR image");
        bind(scan, Action::scan_invitation, 13U);
        make_caption(left + inner - 122, footer, 32, "Device");
        device_name_ = new Fl_Input(left + inner - 88, footer - 2, 88, 26);
        device_name_->maximum_size(static_cast<int>(nudglet::diagnostics::kLocalDropMaximumDeviceNameBytes));
        device_name_->value("Nudglet Desktop");
        consent_ = new Fl_Check_Button(left, footer + 29, inner, 22,
            "I reviewed the exact selected content, names, privacy labels, and sizes; send this selection once.");
        sensitive_ = new Fl_Check_Button(left, footer + 53, inner, 22,
            "I separately approve sending any item classified as sensitive.");
        send_ = make_button(left, footer + 78, 126, "Pair and send", true);
        bind(send_, Action::send, 7U);
        send_page_->end();
    }

    void build_receive_page(int x, int y, int width, int height) {
        receive_page_ = new Fl_Group(x, y, width, height, "Receive");
        receive_page_->begin();
        const int margin = 12;
        const int inner = width - margin * 2;
        auto* explainer = new Fl_Box(x + margin, y + 8, inner, 52,
            "Host a short-lived QR invitation on one numeric private LAN interface. Review the safety code during pairing, then review the authenticated content list before accepting. Items are written into private staging and committed only after integrity checks.");
        explainer->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        make_caption(x + margin, y + 70, 120, "Listen on address");
        interface_address_ = new Fl_Input(x + margin + 124, y + 68, inner - 136, 26);
        interface_address_->maximum_size(static_cast<int>(nudglet::diagnostics::kLocalDropMaximumEndpointBytes));
        interface_address_->tooltip("Enter a numeric private IPv4, IPv6 ULA, or scoped link-local address assigned to this device. Names and public addresses are rejected.");
        make_caption(x + margin, y + 102, 120, "Save received items to");
        destination_ = new Fl_Input(x + margin + 124, y + 100, inner - 230, 26);
        destination_->maximum_size(16'384);
        auto* browse = make_button(x + width - margin - 96, y + 98, 96, "Browse…");
        bind(browse, Action::choose_directory, 8U);
        receive_ = make_button(x + margin, y + 136, 166, "Start receive invite", true);
        bind(receive_, Action::receive, 9U);
        qr_view_ = new Fl_Box(x + margin + 180, y + 136, std::max(120, std::min(220, inner - 190)), std::max(150, height - 160));
        qr_view_->box(FL_DOWN_BOX);
        qr_view_->label("QR invitation appears here");
        if (!has_inbound()) receive_->deactivate();
        const char* receive_note = has_inbound()
            ? "The QR is a one-use bearer invitation. Share it only with the intended desktop. It expires automatically and is erased when the session ends. Firewall policy may block direct LAN connections."
            : "The native direct local-network transport is unavailable in this build.";
        auto* note = new Fl_Box(x + margin + 410, y + 140, std::max(120, inner - 420), std::max(120, height - 164), receive_note);
        note->align(FL_ALIGN_LEFT | FL_ALIGN_INSIDE | FL_ALIGN_WRAP);
        receive_page_->end();
    }

    void set_status(std::string text) {
        const auto safe = clipped(std::move(text), 900U);
        status_->copy_label(safe.c_str());
    }

    void handle(Action action) {
        if (action == Action::change_kind) {
            if (kind_->value() == 2) set_status("Files are bounded to 64 MiB each and read through local no-follow handles.");
            else if (kind_->value() == 3) set_status("Images are local files; no preview, execution, or remote fetch is performed.");
            else if (kind_->value() == 4) set_status("Operation results are manually supplied JSON or an explicitly captured latest dashboard result. Review the draft; it is never sent automatically.");
            else if (kind_->value() == 1) set_status("Only HTTP and HTTPS links are accepted. Links are transferred as text and never opened.");
            return;
        }
        if (action == Action::accept || action == Action::decline) {
            const auto snapshot = state_->consent.snapshot();
            state_->consent.answer(snapshot.id, action == Action::accept);
            return;
        }
        if (action == Action::cancel) {
            if (worker_.joinable()) worker_.request_stop();
            state_->consent.cancel();
            set_status("Cancellation requested. The session will close and uncommitted staging will be discarded.");
            return;
        }
        if (is_busy()) return;
        switch (action) {
        case Action::add_item: add_typed_item(); break;
        case Action::paste_content: paste_typed_content(); break;
        case Action::add_dashboard_result: add_latest_dashboard_result(); break;
        case Action::add_clipboard_text: add_clipboard_text(); break;
        case Action::add_file: choose_files(false); break;
        case Action::add_image: choose_files(true); break;
        case Action::remove_item: remove_selected(); break;
        case Action::clear_items: clear_items(); break;
        case Action::scan_invitation: scan_invitation(); break;
        case Action::select_item: update_preview(); break;
        case Action::send: start_send(); break;
        case Action::receive: start_receive(); break;
        case Action::choose_directory: choose_destination(); break;
        case Action::cancel: case Action::accept: case Action::decline: case Action::change_kind: break;
        }
    }

    [[nodiscard]] bool is_busy() const {
        std::lock_guard lock(state_->mutex);
        return state_->busy;
    }

    [[nodiscard]] bool has_inbound() const noexcept {
        return inbound_ != nullptr || inbound_provider_factory_ != nullptr;
    }

    [[nodiscard]] CrossDeviceHandoffPrivacy selected_privacy() const {
        switch (privacy_->value()) {
        case 0: return CrossDeviceHandoffPrivacy::public_content;
        case 2: return CrossDeviceHandoffPrivacy::sensitive_data;
        case 3: return CrossDeviceHandoffPrivacy::restricted;
        default: return CrossDeviceHandoffPrivacy::personal_data;
        }
    }

    void paste_typed_content() {
        if (content_ == nullptr) return;
        // The button's explicit target is the typed-content editor; pasting never creates or
        // sends a draft. The regular item limits still apply when the user chooses Add typed item.
        Fl::paste(*content_, 0);
        set_status("Clipboard paste requested in the typed-content editor only. Review the pasted text and privacy class before adding it.");
    }

    void add_latest_dashboard_result() {
        if (drafts_.size() >= kMaximumDrafts) {
            set_status("The desktop queue is limited to 32 items. Remove an item before adding the dashboard result.");
            return;
        }
        if (!latest_dashboard_result_) {
            set_status("No latest dashboard-result source was provided to this workspace.");
            return;
        }

        std::optional<std::string> latest;
        try {
            latest = latest_dashboard_result_();
        } catch (...) {
            set_status("The latest dashboard result could not be captured. No draft was added.");
            return;
        }
        if (!latest || latest->empty()) {
            set_status("There is no non-empty latest dashboard result to capture.");
            return;
        }
        StringWiper latest_wiper{*latest};
        if (latest->size() > kMaximumTextBytes) {
            set_status("The latest dashboard result exceeds the 64 KiB capture limit. No draft was added.");
            return;
        }

        std::string body;
        StringWiper body_wiper{body};
        body.reserve(std::min(kMaximumResultBytes, 64U + latest->size() * 6U));
        constexpr std::string_view prefix = "{\"source\":\"latest_dashboard_result\",\"result\":";
        body.append(prefix);
        if (!append_json_string(body, *latest, kMaximumResultBytes - 1U)) {
            set_status("The latest dashboard result is not valid UTF-8 or could not be represented within the JSON draft limit.");
            return;
        }
        body.push_back('}');

        Draft draft;
        draft.id = "item-" + std::to_string(next_item_id_++);
        draft.source = Draft::Source::operation_result;
        draft.display_name = "Latest dashboard result";
        draft.media_type = "application/json";
        draft.privacy = selected_privacy();
        draft.displayed_bytes = body.size();
        draft.body = std::move(body);
        drafts_.push_back(std::move(draft));
        consent_->value(0);
        sensitive_->value(0);
        refresh_drafts();
        if (drafts_.back().privacy == CrossDeviceHandoffPrivacy::restricted)
            set_status("Captured the latest dashboard result as JSON, but its restricted privacy class prevents sending. The review draft remains local.");
        else
            set_status("Captured the latest dashboard result as a bounded JSON operation-result draft. Review the item; sending still requires explicit consent.");
    }

    void add_clipboard_text() {
        if (drafts_.size() >= kMaximumDrafts) {
            set_status("The desktop queue is limited to 32 items. Remove an item before adding clipboard text.");
            return;
        }
        std::optional<std::string> captured;
        if (clipboard_text_) {
            try {
                captured = clipboard_text_();
            } catch (...) {
                captured.reset();
            }
        } else {
            captured = read_clipboard_text();
        }
        if (!captured || captured->empty()) {
            set_status("The clipboard contains no text to capture. Nothing was added.");
            return;
        }
        StringWiper captured_wiper{*captured};
        if (captured->size() > kMaximumTextBytes) {
            set_status("Clipboard text exceeds the 64 KiB text limit. Nothing was added.");
            return;
        }
        if (!valid_utf8(*captured)) {
            set_status("Clipboard text is not valid UTF-8. Nothing was added.");
            return;
        }

        Draft draft;
        draft.id = "item-" + std::to_string(next_item_id_++);
        draft.source = Draft::Source::text;
        draft.display_name = "Text";
        draft.media_type = "text/plain";
        draft.privacy = selected_privacy();
        draft.displayed_bytes = captured->size();
        draft.body = std::move(*captured);
        drafts_.push_back(std::move(draft));
        consent_->value(0);
        sensitive_->value(0);
        refresh_drafts();
        if (drafts_.back().privacy == CrossDeviceHandoffPrivacy::restricted)
            set_status("Captured clipboard text, but its restricted privacy class prevents sending. The review draft remains local.");
        else
            set_status("Captured clipboard text as one reviewed text draft. Sending still requires explicit consent.");
    }

    void add_typed_item() {
        if (drafts_.size() >= kMaximumDrafts) { set_status("The desktop queue is limited to 32 items."); return; }
        std::string name = name_->value() ? name_->value() : "";
        StringWiper name_wiper{name};
        std::string body = content_->value() ? content_->value() : "";
        StringWiper body_wiper{body};
        Draft draft;
        draft.id = "item-" + std::to_string(next_item_id_++);
        draft.privacy = selected_privacy();
        if (kind_->value() == 0) {
            if (body.empty() || body.size() > kMaximumTextBytes) { set_status("Enter text up to 64 KiB."); return; }
            draft.source = Draft::Source::text;
            draft.display_name = "Text";
            draft.media_type = "text/plain";
            draft.displayed_bytes = body.size();
            draft.body = std::move(body);
        } else if (kind_->value() == 1) {
            if (body.empty() || body.size() > 4'096U) { set_status("Enter one HTTP or HTTPS URL up to 4 KiB."); return; }
            draft.source = Draft::Source::link;
            draft.display_name = "Link";
            draft.media_type = "text/uri-list";
            draft.displayed_bytes = body.size();
            draft.body = std::move(body);
        } else if (kind_->value() == 4) {
            if (name.empty() || name.size() > 128U || body.empty() || body.size() > kMaximumResultBytes) {
                set_status("Enter an operation ID and JSON result up to 1 MiB."); return;
            }
            draft.source = Draft::Source::operation_result;
            draft.display_name = name;
            draft.media_type = "application/json";
            draft.displayed_bytes = body.size();
            draft.body = std::move(body);
        } else {
            set_status("Use Choose file or Choose image for binary content.");
            return;
        }
        drafts_.push_back(std::move(draft));
        consent_->value(0);
        sensitive_->value(0);
        refresh_drafts();
        if (drafts_.back().privacy == CrossDeviceHandoffPrivacy::restricted)
            set_status("Restricted content cannot be sent. Remove it or choose a permitted privacy class.");
        else
            set_status("Added one explicit item to the reviewed selection. Consent was reset after the list changed.");
    }

    void choose_files(bool image) {
        if (drafts_.size() >= kMaximumDrafts) { set_status("The desktop queue is limited to 32 items."); return; }
        Fl_Native_File_Chooser chooser;
        chooser.title(image ? "Choose local images" : "Choose local files");
        chooser.type(Fl_Native_File_Chooser::BROWSE_MULTI_FILE);
        chooser.options(Fl_Native_File_Chooser::NO_OPTIONS);
        if (chooser.show() != 0) return;
        std::uint64_t total{};
        for (const auto& item : drafts_) total += item.displayed_bytes;
        std::size_t added{};
        for (int i = 0; i < chooser.count() && drafts_.size() < kMaximumDrafts; ++i) {
            const auto path = std::filesystem::u8path(chooser.filename(i));
            std::error_code error;
            const auto status = std::filesystem::symlink_status(path, error);
            if (error || std::filesystem::is_symlink(status) || !std::filesystem::is_regular_file(status)) continue;
            const auto basename = path_utf8(path.filename());
            if (!safe_basename(basename)) continue;
            const auto size = std::filesystem::file_size(path, error);
            if (error || size > kMaximumPayloadBytes || size > kMaximumTotalBytes - std::min(total, kMaximumTotalBytes)) continue;
            std::string media = "application/octet-stream";
            if (image) {
                const auto extension = path_utf8(path.extension());
                std::string lower = extension;
                std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lower == ".png") media = "image/png";
                else if (lower == ".jpg" || lower == ".jpeg") media = "image/jpeg";
                else if (lower == ".gif") media = "image/gif";
                else if (lower == ".webp") media = "image/webp";
                else if (lower == ".bmp") media = "image/bmp";
                else continue;
            }
            const bool duplicate = std::any_of(drafts_.begin(), drafts_.end(), [&path](const Draft& draft) { return draft.path == path; });
            if (duplicate) continue;
            Draft draft;
            draft.source = image ? Draft::Source::image : Draft::Source::file;
            draft.id = "item-" + std::to_string(next_item_id_++);
            draft.display_name = basename;
            draft.media_type = std::move(media);
            draft.privacy = selected_privacy();
            draft.path = path;
            draft.displayed_bytes = size;
            drafts_.push_back(std::move(draft));
            total += size;
            ++added;
        }
        if (added > 0U) {
            consent_->value(0);
            sensitive_->value(0);
            refresh_drafts();
            set_status("Items added. Review names, size, type, and privacy class; consent was reset after the list changed.");
        } else {
            set_status("No eligible item was added. Files must be ordinary bounded local files; images must be PNG, JPEG, GIF, WebP, or BMP.");
        }
    }

    void remove_selected() {
        const int selected = drafts_browser_->value();
        if (selected < 1 || static_cast<std::size_t>(selected) > drafts_.size()) return;
        auto& item = drafts_[static_cast<std::size_t>(selected - 1)];
        wipe(item.id); wipe(item.display_name); wipe(item.media_type); wipe(item.body);
        drafts_.erase(drafts_.begin() + selected - 1);
        consent_->value(0); sensitive_->value(0);
        refresh_drafts();
    }

    void clear_items() {
        wipe_drafts(drafts_);
        consent_->value(0); sensitive_->value(0);
        refresh_drafts();
        set_status("The selected content list was cleared.");
    }

    void refresh_drafts() {
        drafts_browser_->clear();
        for (const auto& draft : drafts_) {
            std::string row = safe_display(draft.display_name);
            row.append("  — ").append(draft.source == Draft::Source::file ? "file" :
                                         draft.source == Draft::Source::image ? "image" :
                                         draft.source == Draft::Source::text ? "text" :
                                         draft.source == Draft::Source::link ? "link" : "operation result");
            row.append(" — ").append(std::string(nudglet::diagnostics::to_string(draft.privacy)));
            row.append(" — ").append(std::to_string(draft.displayed_bytes)).append(" bytes");
            drafts_browser_->add(row.c_str());
        }
        update_preview();
        const bool blocked_restricted = std::any_of(drafts_.begin(), drafts_.end(), [](const Draft& draft) {
            return draft.privacy == CrossDeviceHandoffPrivacy::restricted;
        });
        if (drafts_.empty() || blocked_restricted || !consent_->value()) send_->deactivate();
        else send_->activate();
    }

    void update_preview() {
        const int selected = drafts_browser_->value();
        if (selected < 1 || static_cast<std::size_t>(selected) > drafts_.size()) {
            preview_->value("Select an item to review its content or file metadata.");
            return;
        }
        const auto& draft = drafts_[static_cast<std::size_t>(selected - 1)];
        std::string detail = "Type: ";
        detail.append(draft.source == Draft::Source::file ? "file" : draft.source == Draft::Source::image ? "image" :
                      draft.source == Draft::Source::text ? "text" : draft.source == Draft::Source::link ? "link" : "operation result");
        detail.append("\nName: ").append(safe_display(draft.display_name));
        detail.append("\nPrivacy: ").append(std::string(nudglet::diagnostics::to_string(draft.privacy)));
        detail.append("\nSize: ").append(std::to_string(draft.displayed_bytes)).append(" bytes");
        if (!draft.path.empty()) detail.append("\nSource path stays on this device: ").append(safe_display(path_utf8(draft.path)));
        if (draft.source == Draft::Source::text || draft.source == Draft::Source::link || draft.source == Draft::Source::operation_result)
            detail.append("\n\nContent:\n").append(clipped(safe_display(draft.body), 3'500U));
        else detail.append("\n\nBinary contents are not previewed. Review the local file in its source application before selecting it.");
        preview_->value(clipped(std::move(detail), 4'000U).c_str());
    }

    void start_send() {
        if (is_busy() || drafts_.empty()) return;
        const std::string invitation = invitation_->value() ? invitation_->value() : "";
        const std::string device = device_name_->value() ? device_name_->value() : "";
        if (!outbound_ && (invitation.empty() || invitation.size() > kMaximumInviteBytes || device.empty())) {
            set_status("Paste the receiver's short-lived QR invitation and enter a device name."); return;
        }
        if (!consent_->value()) { set_status("Review the complete selected list and explicitly approve sending it."); return; }
        const bool has_sensitive = std::any_of(drafts_.begin(), drafts_.end(), [](const Draft& draft) {
            return draft.privacy == CrossDeviceHandoffPrivacy::sensitive_data;
        });
        if (has_sensitive && !sensitive_->value()) {
            set_status("Sensitive items need a separate explicit confirmation."); return;
        }
        if (std::any_of(drafts_.begin(), drafts_.end(), [](const Draft& draft) {
                return draft.privacy == CrossDeviceHandoffPrivacy::restricted;
            })) {
            set_status("Restricted content cannot be sent through Cross-Device Handoff."); return;
        }
        const auto drafts = drafts_;
        const auto external_transport = outbound_;
        auto state = state_;
        const bool sensitive_confirmed = !has_sensitive || sensitive_->value();
        consent_->value(0);
        sensitive_->value(0);
        start_worker("Preparing the reviewed selection. No content is sent before the paired receiver accepts.",
            [state, drafts, invitation, device, external_transport, sensitive_confirmed](std::stop_token cancellation) mutable {
                DraftWiper draft_wiper{drafts};
                struct InvitationWiper { std::string& value; ~InvitationWiper() { wipe(value); } } invitation_wiper{invitation};
                std::vector<CrossDeviceHandoffPayload> payloads;
                PayloadWiper payload_wiper{payloads};
                payloads.reserve(drafts.size());
                std::uint64_t total{};
                for (const auto& draft : drafts) {
                    if (cancellation.stop_requested()) { finish_worker(state, "Sending was cancelled before the offer was created."); return; }
                    CrossDeviceHandoffContent content;
                    if (draft.source == Draft::Source::file || draft.source == Draft::Source::image) {
                        auto read = read_local_file(draft.path, kMaximumPayloadBytes, cancellation);
                        if (read.error) { finish_worker(state, *read.error == nudglet::OperationErrorCode::cancelled ?
                            "Sending was cancelled while reading local files." :
                            "A selected file was not an unchanged ordinary local file within the size limit."); return; }
                        if (read.bytes.size() != draft.displayed_bytes || read.bytes.size() > kMaximumTotalBytes - total) {
                            finish_worker(state, "A selected file changed or the transfer exceeds the 128 MiB total limit. Review and select again."); return;
                        }
                        if (draft.source == Draft::Source::image && !image_signature_matches(read.bytes, draft.media_type)) {
                            finish_worker(state, "A selected image's contents do not match its declared image type. No data was sent."); return;
                        }
                        total += read.bytes.size();
                        if (draft.source == Draft::Source::image) {
                            CrossDeviceHandoffImage image;
                            image.filename = draft.display_name; image.media_type = draft.media_type;
                            image.privacy = draft.privacy; image.bytes = std::move(read.bytes); content = std::move(image);
                        } else {
                            CrossDeviceHandoffFile file;
                            file.filename = draft.display_name; file.media_type = draft.media_type;
                            file.privacy = draft.privacy; file.bytes = std::move(read.bytes); content = std::move(file);
                        }
                    } else if (draft.source == Draft::Source::text) {
                        total += draft.body.size(); content = CrossDeviceHandoffText{draft.body, draft.privacy};
                    } else if (draft.source == Draft::Source::link) {
                        total += draft.body.size(); content = nudglet::diagnostics::CrossDeviceHandoffLink{draft.body, draft.privacy};
                    } else {
                        total += draft.body.size();
                        content = CrossDeviceHandoffOperationResult{draft.display_name, draft.body, draft.privacy};
                    }
                    if (total > kMaximumTotalBytes) { finish_worker(state, "The selection exceeds the 128 MiB total transfer limit."); return; }
                    payloads.push_back({draft.id, std::move(content)});
                }
                const auto now = std::chrono::system_clock::now();
                const auto now_ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
                if (now_ms < 0 || now_ms > std::numeric_limits<std::int64_t>::max() -
                                               nudglet::diagnostics::kCrossDeviceHandoffMaximumLifetimeMs) {
                    finish_worker(state, "The temporary offer lifetime could not be represented safely."); return;
                }
                auto manifest_result = nudglet::diagnostics::create_cross_device_handoff_manifest(
                    "desktop-handoff-" + std::to_string(now_ms), now_ms,
                    now_ms + nudglet::diagnostics::kCrossDeviceHandoffMaximumLifetimeMs, payloads);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&manifest_result)) {
                    finish_worker(state, result_message(*failure)); return;
                }
                auto manifest = std::get<CrossDeviceHandoffManifest>(std::move(manifest_result));
                CrossDeviceHandoffSelection selection;
                selection.sender_confirmed = true;
                selection.sensitive_content_confirmed = sensitive_confirmed;
                for (const auto& item : payloads) selection.payload_ids.push_back(item.id);
                DesktopJoinProvider provider(state, invitation, device);
                nudglet::diagnostics::LocalNetworkDropHandoffAdapter native_adapter(provider);
                auto& transport = external_transport ? *external_transport :
                    static_cast<nudglet::diagnostics::CrossDeviceHandoffTransportAdapter&>(native_adapter);
                const auto deadline = std::chrono::system_clock::time_point(
                    std::chrono::duration_cast<std::chrono::system_clock::duration>(
                        std::chrono::milliseconds(manifest.expires_at_unix_ms)));
                ScopedDeadlineCancellation transfer_deadline(cancellation, deadline);
                const auto report = nudglet::diagnostics::transfer_cross_device_handoff(
                    manifest, selection, payloads, now_ms, transport, transfer_deadline.token());
                std::string message;
                switch (report.status) {
                case nudglet::diagnostics::CrossDeviceHandoffTransferStatus::completed:
                    message = "Transfer complete. The receiver confirmed integrity-verified receipt of " +
                        std::to_string(report.payloads.size()) + " selected item(s)."; break;
                case nudglet::diagnostics::CrossDeviceHandoffTransferStatus::partial_failure:
                    message = "Transfer ended with a partial result. Review the receiver's saved items before retrying."; break;
                case nudglet::diagnostics::CrossDeviceHandoffTransferStatus::cancelled:
                    message = "Sending was cancelled or declined. The temporary session was closed."; break;
                case nudglet::diagnostics::CrossDeviceHandoffTransferStatus::expired:
                    message = "The invitation or temporary handoff session expired."; break;
                case nudglet::diagnostics::CrossDeviceHandoffTransferStatus::failed:
                    message = report.error.empty() ? "The paired encrypted transfer did not complete." : clipped(report.error, 700U); break;
                }
                finish_worker(state, std::move(message));
            });
        invitation_->value("");
    }

    void scan_invitation() {
        if (is_busy()) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose an image containing one pairing QR invitation");
        chooser.type(Fl_Native_File_Chooser::BROWSE_FILE);
        chooser.options(Fl_Native_File_Chooser::NO_OPTIONS);
        if (chooser.show() != 0 || chooser.count() == 0) return;
        const auto path = std::filesystem::u8path(chooser.filename());
        auto state = state_;
        start_worker("Reading the selected local image for exactly one QR invitation…",
            [state, path](std::stop_token cancellation) {
                using namespace nudglet::diagnostics;
                RasterImageDecodeOptions image_options;
                image_options.maximum_input_bytes = 16U << 20U;
                image_options.maximum_pixels = 4U << 20U;
                image_options.maximum_dimension = 4'096U;
                image_options.maximum_output_bytes = 16U << 20U;
                auto image_result = decode_raster_image_file(path, image_options, cancellation);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&image_result)) {
                    finish_worker(state, result_message(*failure)); return;
                }
                auto image = std::get<DecodedRasterImage>(std::move(image_result));
                UniversalCodeReaderOptions options;
                options.maximum_symbols = 4U;
                options.maximum_payload_bytes = kMaximumInviteBytes;
                CodeImageView view{image.rgb24, image.width, image.height, image.row_stride,
                                   CodeImagePixelFormat::rgb24};
                auto decoded = decode_universal_codes(view, options, cancellation);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&decoded)) {
                    finish_worker(state, result_message(*failure)); return;
                }
                const auto& report = std::get<UniversalCodeReaderReport>(decoded);
                if (report.results_truncated) {
                    finish_worker(state, "The QR scanner found more symbols than its limit. Choose an image with one invitation."); return;
                }
                std::vector<std::string> invitations;
                for (const auto& code : report.codes) {
                    if (code.format == "QRCode" && !code.text.empty() && code.text.size() <= kMaximumInviteBytes)
                        invitations.push_back(code.text);
                }
                if (invitations.size() != 1U) {
                    finish_worker(state, "The image must contain exactly one readable QR invitation within the size limit."); return;
                }
                std::lock_guard lock(state->mutex);
                wipe(state->decoded_invitation);
                state->decoded_invitation = std::move(invitations.front());
                state->status = "One QR invitation was decoded locally. Review the selected items and confirm before sending.";
                state->busy = false;
            });
    }

    void start_receive() {
        if (is_busy() || !has_inbound()) return;
        const std::string address = interface_address_->value() ? interface_address_->value() : "";
        const std::string path = destination_->value() ? destination_->value() : "";
        if (address.empty()) { set_status("Enter the numeric private LAN address for this device's receiving interface."); return; }
        if (path.empty()) { set_status("Choose an existing local folder for received items."); return; }
        std::error_code error;
        const auto directory = std::filesystem::u8path(path);
        if (!std::filesystem::is_directory(directory, error) || error) {
            set_status("The receive destination must be an existing local folder."); return;
        }
        std::shared_ptr<CrossDeviceHandoffInboundProvider> session_provider;
        CrossDeviceHandoffInboundProvider* provider = inbound_;
        if (provider == nullptr) {
            std::unique_ptr<CrossDeviceHandoffInboundProvider> provisioned;
            try {
                provisioned = inbound_provider_factory_();
            } catch (...) {
                provisioned.reset();
            }
            if (!provisioned) {
                set_status("The native direct local-network transport is unavailable in this build.");
                return;
            }
            session_provider = std::shared_ptr<CrossDeviceHandoffInboundProvider>(std::move(provisioned));
            provider = session_provider.get();
        }
        auto state = state_;
        start_worker("Starting a short-lived receive invitation. The QR and peer safety code are shown locally.",
            [state, provider, session_provider, directory, address](std::stop_token cancellation) {
                (void)session_provider; // Keeps the one-use provider alive for this session only.
                const auto invitation_ready = [state](std::string_view invitation,
                    std::chrono::system_clock::time_point expiry) -> bool {
                    std::string error;
                    auto qr = make_qr(invitation, error);
                    if (!qr) { publish_status(state, error.empty() ? "Could not build the local invitation QR." : error); return false; }
                    std::lock_guard lock(state->mutex);
                    state->invitation.assign(invitation);
                    state->invitation_expiry = expiry;
                    state->qr = std::move(qr);
                    state->status = "QR invitation ready. Share it only with the intended peer; it expires automatically.";
                    return true;
                };
                const auto confirm_peer = [state](const LocalDropPeerConfirmation& peer,
                    std::chrono::system_clock::time_point expiry, std::stop_token token) {
                    std::uint64_t id{};
                    { std::lock_guard lock(state->mutex); id = ++state->prompt_sequence; }
                    return state->consent.request(PromptKind::peer, peer_prompt(peer), id, expiry, token);
                };
                auto opened = provider->open_channel(address, invitation_ready, confirm_peer, cancellation);
                if (const auto* failure = std::get_if<nudglet::OperationError>(&opened)) {
                    finish_worker(state, result_message(*failure)); return;
                }
                auto channel = std::get<std::unique_ptr<CrossDeviceHandoffInboundChannel>>(std::move(opened));
                if (!channel) { finish_worker(state, "The native receive provider returned no paired channel."); return; }
                auto& session = channel->secure_session();
                auto& transport = channel->record_transport();
                if (!session.active() || !session.paired_peer_verified() || !session.peer_explicitly_confirmed() ||
                    !session.encrypted_transport()) {
                    session.cancel(); transport.close();
                    finish_worker(state, "The receive session was not an active, confirmed encrypted pairing."); return;
                }
                ScopedDeadlineCancellation session_deadline(cancellation, session.expires_at());
                const auto token = session_deadline.token();
                const auto sink_factory = [directory](const nudglet::diagnostics::LocalDropHandoffPayloadDescriptor& item)
                    -> nudglet::OperationResult<std::unique_ptr<nudglet::diagnostics::LocalDropStagingSink>> {
                    if (item.total_bytes > kMaximumPayloadBytes)
                        return nudglet::OperationError{nudglet::OperationErrorCode::invalid_input,
                                                       "An offered item exceeds the desktop per-item receive limit."};
                    auto sink = PrivateFileLocalDropStagingSink::create(directory, kMaximumPayloadBytes);
                    if (const auto* failure = std::get_if<nudglet::OperationError>(&sink)) return *failure;
                    std::unique_ptr<nudglet::diagnostics::LocalDropStagingSink> base =
                        std::get<std::unique_ptr<PrivateFileLocalDropStagingSink>>(std::move(sink));
                    return base;
                };
                const auto decision = [state](const LocalDropHandoffOffer& offer, std::stop_token decision_token)
                    -> nudglet::OperationResult<bool> {
                    std::string rejection;
                    const auto text = offer_review(offer, rejection);
                    if (!rejection.empty()) { publish_status(state, rejection + " No content was accepted."); return false; }
                    std::uint64_t id{};
                    { std::lock_guard lock(state->mutex); id = ++state->prompt_sequence; }
                    const bool accepted = state->consent.request(PromptKind::offer, text, id,
                                                                  offer.expires_at, decision_token);
                    publish_status(state, accepted ?
                        "You accepted this exact authenticated list. Receiving into private staging; no item is opened.":
                        "The offer was declined. No item content was accepted.");
                    return accepted;
                };
                const auto report = nudglet::diagnostics::receive_local_network_drop_handoff(
                    session, transport, sink_factory, decision, token);
                std::string message;
                switch (report.status) {
                case nudglet::diagnostics::LocalNetworkDropHandoffReceiveStatus::completed:
                    message = "Receive complete. " + std::to_string(report.committed_payloads.size()) +
                        " item(s) were hash checked and saved without overwriting. None was opened or executed."; break;
                case nudglet::diagnostics::LocalNetworkDropHandoffReceiveStatus::declined:
                    message = "The authenticated offer was declined or exceeded receive limits. No item content was accepted."; break;
                case nudglet::diagnostics::LocalNetworkDropHandoffReceiveStatus::cancelled:
                    message = "Receive was cancelled. Incomplete private staging data was discarded."; break;
                case nudglet::diagnostics::LocalNetworkDropHandoffReceiveStatus::expired:
                    message = "The paired session or offer expired. Incomplete private staging data was discarded."; break;
                case nudglet::diagnostics::LocalNetworkDropHandoffReceiveStatus::failed:
                    message = "The transfer did not complete. Incomplete private staging data was discarded."; break;
                }
                finish_worker(state, std::move(message));
            });
    }

    void choose_destination() {
        if (is_busy()) return;
        Fl_Native_File_Chooser chooser;
        chooser.title("Choose a local receive folder");
        chooser.type(Fl_Native_File_Chooser::BROWSE_DIRECTORY);
        chooser.options(Fl_Native_File_Chooser::NO_OPTIONS);
        if (chooser.show() == 0 && chooser.count() > 0) destination_->value(chooser.filename());
    }

    void start_worker(std::string initial, std::function<void(std::stop_token)> work) {
        if (worker_.joinable()) worker_.join();
        {
            std::lock_guard lock(state_->mutex);
            state_->busy = true;
            state_->status = std::move(initial);
            state_->qr.reset();
        }
        state_->consent.cancel();
        auto state = state_;
        worker_ = std::jthread([state, work = std::move(work)](std::stop_token token) mutable {
            try {
                work(token);
            } catch (...) {
                finish_worker(state, "The handoff could not complete. The temporary session was closed and uncommitted staging discarded.");
            }
        });
        update_buttons();
    }

    static void publish_status(const std::shared_ptr<SharedState>& state, std::string message) {
        std::lock_guard lock(state->mutex);
        state->status = clipped(std::move(message), 900U);
    }

    static void finish_worker(const std::shared_ptr<SharedState>& state, std::string message) {
        std::lock_guard lock(state->mutex);
        state->status = clipped(std::move(message), 900U);
        state->busy = false;
        wipe(state->invitation);
        wipe(state->decoded_invitation);
        state->invitation_expiry = {};
        state->qr.reset();
    }

    void poll_state() {
        std::string status;
        std::string decoded_invitation;
        std::shared_ptr<InvitationQr> qr;
        std::chrono::system_clock::time_point expiry;
        bool busy{};
        {
            std::lock_guard lock(state_->mutex);
            status = state_->status;
            qr = state_->qr;
            expiry = state_->invitation_expiry;
            busy = state_->busy;
            decoded_invitation = std::move(state_->decoded_invitation);
            wipe(state_->decoded_invitation);
        }
        if (!decoded_invitation.empty()) {
            invitation_->value(decoded_invitation.c_str());
            wipe(decoded_invitation);
        }
        if (expiry > std::chrono::system_clock::now()) {
            const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(expiry - std::chrono::system_clock::now()).count();
            status.append(qr ? " Invitation expires in " : " Pairing invitation expires in ")
                .append(std::to_string(std::max<std::int64_t>(0, seconds))).append(" seconds.");
        }
        set_status(std::move(status));
        if (qr != displayed_qr_) {
            if (qr_image_) { qr_view_->image(nullptr); qr_image_.reset(); }
            displayed_qr_ = qr;
            if (qr) {
                qr_image_ = std::make_unique<Fl_RGB_Image>(qr->rgb.data(), static_cast<int>(qr->width),
                                                            static_cast<int>(qr->height), 3);
                qr_image_->scale(qr_view_->w() - 12, qr_view_->h() - 12, 1, 1);
                qr_view_->image(qr_image_.get());
                qr_view_->label("");
            } else {
                qr_view_->label("QR invitation appears here");
            }
            qr_view_->redraw();
        }
        const auto prompt = state_->consent.snapshot();
        if (prompt.kind == PromptKind::none) {
            if (prompt_visible_) {
                prompt_->value("");
                prompt_->hide(); accept_->hide(); decline_->hide(); prompt_visible_ = false;
            }
        } else {
            prompt_->value(prompt.text.c_str());
            prompt_->show(); accept_->show(); decline_->show();
            prompt_visible_ = true;
            accept_->label(prompt.kind == PromptKind::offer ? "Accept offer" : "Confirm peer");
        }
        update_buttons(busy);
    }

    void update_buttons(bool busy_value = false) {
        const bool busy = busy_value || is_busy();
        if (busy) {
            cancel_->activate(); add_->deactivate(); add_file_->deactivate(); add_image_->deactivate();
            remove_->deactivate(); clear_->deactivate(); paste_content_->deactivate();
            add_dashboard_result_->deactivate(); add_clipboard_text_->deactivate();
            receive_->deactivate(); send_->deactivate();
        } else {
            cancel_->deactivate(); add_->activate(); add_file_->activate(); add_image_->activate();
            remove_->activate(); clear_->activate(); paste_content_->activate();
            add_dashboard_result_->activate(); add_clipboard_text_->activate();
            if (inbound_ || inbound_provider_factory_) receive_->activate(); else receive_->deactivate();
            refresh_send_button();
        }
    }

    void refresh_send_button() {
        const bool restricted = std::any_of(drafts_.begin(), drafts_.end(), [](const Draft& draft) {
            return draft.privacy == CrossDeviceHandoffPrivacy::restricted;
        });
        if (!drafts_.empty() && !restricted && consent_->value()) send_->activate();
        else send_->deactivate();
    }

    Fl_Tabs* parent_{};
    std::shared_ptr<SharedState> state_;
    nudglet::diagnostics::CrossDeviceHandoffTransportAdapter* outbound_{};
    CrossDeviceHandoffInboundProvider* inbound_{};
    CrossDeviceHandoffWorkspace::InboundProviderFactory inbound_provider_factory_;
    Fl_Group* page_{};
    Fl_Tabs* tabs_{};
    Fl_Group* send_page_{};
    Fl_Group* receive_page_{};
    Fl_Box* status_{};
    Fl_Multiline_Input* prompt_{};
    Fl_Button* accept_{};
    Fl_Button* decline_{};
    Fl_Button* cancel_{};
    Fl_Choice* kind_{};
    Fl_Choice* privacy_{};
    Fl_Input* name_{};
    Fl_Multiline_Input* content_{};
    Fl_Hold_Browser* drafts_browser_{};
    Fl_Multiline_Input* preview_{};
    Fl_Input* invitation_{};
    Fl_Input* device_name_{};
    Fl_Check_Button* consent_{};
    Fl_Check_Button* sensitive_{};
    Fl_Button* add_{};
    Fl_Button* add_file_{};
    Fl_Button* add_image_{};
    Fl_Button* remove_{};
    Fl_Button* clear_{};
    Fl_Button* paste_content_{};
    Fl_Button* add_dashboard_result_{};
    Fl_Button* add_clipboard_text_{};
    Fl_Button* send_{};
    Fl_Input* interface_address_{};
    Fl_Input* destination_{};
    Fl_Button* receive_{};
    Fl_Box* qr_view_{};
    CrossDeviceHandoffWorkspace::LatestDashboardResult latest_dashboard_result_;
    CrossDeviceHandoffWorkspace::ClipboardText clipboard_text_;
    std::vector<Draft> drafts_;
    std::uint64_t next_item_id_{1U};
    std::array<ActionContext, 17U> contexts_{};
    std::jthread worker_;
    std::unique_ptr<Fl_RGB_Image> qr_image_;
    std::shared_ptr<InvitationQr> displayed_qr_;
    bool poll_scheduled_{};
    bool prompt_visible_{};
};

CrossDeviceHandoffWorkspace::CrossDeviceHandoffWorkspace(
    Fl_Tabs& parent_tabs, diagnostics::CrossDeviceHandoffTransportAdapter* outbound_transport,
    CrossDeviceHandoffInboundProvider* inbound_provider,
    CrossDeviceHandoffWorkspace::LatestDashboardResult latest_dashboard_result,
    CrossDeviceHandoffWorkspace::ClipboardText clipboard_text,
    CrossDeviceHandoffWorkspace::InboundProviderFactory inbound_provider_factory)
    : impl_(std::make_unique<Impl>(parent_tabs, outbound_transport, inbound_provider,
                                   std::move(latest_dashboard_result), std::move(clipboard_text),
                                   std::move(inbound_provider_factory))) {}

CrossDeviceHandoffWorkspace::~CrossDeviceHandoffWorkspace() = default;

} // namespace nudglet::desktop
